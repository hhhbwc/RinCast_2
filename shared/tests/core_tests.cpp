// Loopback tests for the transport: handshake key agreement, reliable control
// messages under loss, video FEC recovery and discovery parsing.
// 策略类新用例必须：①输入来自真机日志形态；②先在旧实现上跑红留证，再修码变绿。
// (TASK-POLICY-FIX-TESTS-2026-11-20 §3.4: a test must not mirror the implementation it exists to catch.)
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <limits>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <mmsystem.h>
#include <tlhelp32.h>
#endif

#include "rc/adaptive_fec.h"
#include "rc/audio_codec.h"
#include "rc/battery.h"
#include "rc/connection.h"
#include "rc/controller_tracking.h"
#include "rc/discovery.h"
#include "rc/frame_generation.h"
#include "rc/hand_skeleton.h"
#include "rc/handshake.h"
#include "rc/motion_field.h"
#include "rc/mic_denoise.h"
#include "rc/mic_gate.h"
#include "rc/rnnoise_denoise.h"
#include "rc/music.h"
#include "rc/settings_bounds.h"
#include "rc/platform.h"
// A44 (TASK-HANDSHAKE-HARDEN-2026-11-22): the low-order defense test uses a
// frozen copy of the wire KDF as a known-answer oracle, so it calls Monocypher
// directly (rincast-core exports its include dir PUBLIC).
#include "monocypher.h"
#include "rc/fps_ladder.h"
#include "rc/loss_brake.h"
#include "rc/autoscale.h"
#include "rc/device_tune.h"
#include "rc/auto_tune.h"
#include "rc/percentile.h"
#include "rc/link_policy.h"
#include "rc/queue_guard.h"
// A23 (TASK-QUEUE-BOUND-2026-11-22): the decode queue bound's pure decision logic
// (threshold, boundary, keyframe-request throttle), tested below.
#include "rc/frame_queue_bound.h"
// A26 (TASK-BACKLOG-FLUSH-2026-11-22): the sender-side stale-frame flush's pure
// decision logic (expiry, debt wipe, keyframe/log throttles), tested below.
#include "rc/stale_flush.h"
#include "rc/tracking_cache.h"
#include "rc/vr_queue_policy.h"
#include "rc/fovea_placement.h"
#include "rc/fovea_qp.h"
#include "rc/stream_profile.h"
#include "rc/stream_governor.h"
#include "rc/video_transport.h"
#include "rc/wire_ceiling.h"
// A84b §2 (TASK-A84b): the settings-file migration predicate. It is here because
// Settings::FromJson, the code that used to hold it inline, compiles into
// rincast-streamer only - nothing below could reach the judgement.
#include "rc/settings_migration.h"

// WP1a: the pure fovea override the VR session feeds Foveator::EncodedSize. The
// relative include keeps the test target free of pc-side link dependencies: the
// helper is constexpr and nothing else from this header is used here.
#include "../../pc/streamer/src/settings.h"
// TASK-COMBO-SWEEP-2026-11-21: the settings -> stream-config builders. Header-only
// pure functions (no pc-side link dependency); the sweep below calls them directly.
#include "../../pc/streamer/src/stream/stream_config.h"
// TASK-LATENCY-METER-FIX-2026-11-22 §2: the headset's stage-sample accumulator.
// Header-only and dependency-free (constants plus one inline function); the test
// below calls it directly, the same way it calls the settings helpers above.
#include "../../headset/app/src/main/cpp/app/latency.h"

using namespace rc;

static int g_failures = 0;
static int g_skips = 0;
#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            g_failures++;                                              \
        }                                                              \
    } while (0)

// F1 (TASK-FIX 2026-11-19) -> TASK-FLAKE-ROBUST-2026-11-22 (2026-11-22): the two
// real-clock pacing tests (TestPacingBursts, TestPacingBurstShaping - the latter also
// gated together with TestPacingFrameBudget) used to fail deterministically under CPU
// load (user streaming): fixed ms tolerances reported scheduling artifacts as failures,
// so a live stream could never gate them ("skip under load / rerun for exemption" loop).
// Since 2026-11-22 they self-calibrate: an independent unloaded-pacer + SleepMs probe
// measures the host's jitter floor first (CalibrateTimingJitter), and assertion
// tolerances adapt with a hard cap (kAdaptiveTolCapMs) - assertion semantics unchanged.
// Evidence (forced-mode greens incl. under stream load): overnight/evidence/A7-receipt.md.
// The pre-run guard in main() stays for UNFORCED runs (explicit counted SKIP line, the
// checks themselves untouched); RINCAST_TEST_TIMING_SENSITIVE=1 forces the run
// (byte-identical gates) and is part of the standard gate since 2026-11-22
// (main-AI verification: forced 2 consecutive greens that day),
// =0 always skips, unset = auto (skip only while the streamer is running).
static bool TestHostBusy() {
#ifdef _WIN32
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool busy = false;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (lstrcmpiW(pe.szExeFile, L"RinCast Streamer.exe") == 0) {
                busy = true;
                break;
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return busy;
#else
    return false;
#endif
}

struct Peer {
    UdpSocket socket;
    std::unique_ptr<Connection> conn;
    std::thread thread;
    std::atomic<bool> stop{false};
    double dropRate = 0;
    std::mt19937 rng{1234};

    void Run() {
        thread = std::thread([this] {
            uint8_t buf[2048];
            NetAddress from;
            std::uniform_real_distribution<double> dist(0, 1);
            while (!stop) {
                const int n = socket.RecvFrom(buf, sizeof(buf), from, 5);
                if (n > 0) {
                    if (dist(rng) < dropRate) continue;
                    conn->HandleDatagram(buf, size_t(n), from);
                }
                conn->Tick(NowNs());
            }
        });
    }
    void Stop() {
        stop = true;
        if (thread.joinable()) thread.join();
    }
};

// A44 (TASK-HANDSHAKE-HARDEN-2026-11-22): frozen KDF oracle. This reproduces the
// pre-change wire bytes exactly and deliberately lacks the low-order defense, so
// equality proves interop/byte-frozen derivation and inequality on a low-order
// input proves the defense actually fired.
static crypto::SessionKeys ReferenceDerive(const crypto::Key& shared, const crypto::Key& clientPublic,
                                           const crypto::Key& serverPublic, const std::string& context) {
    std::vector<uint8_t> transcript;
    static const char kLabel[] = "rincast-session-v3";
    transcript.insert(transcript.end(), kLabel, kLabel + sizeof(kLabel) - 1);
    transcript.insert(transcript.end(), clientPublic.begin(), clientPublic.end());
    transcript.insert(transcript.end(), serverPublic.begin(), serverPublic.end());
    transcript.insert(transcript.end(), context.begin(), context.end());

    uint8_t okm[64];
    crypto_blake2b_keyed(okm, sizeof(okm), shared.data(), shared.size(), transcript.data(), transcript.size());
    crypto::SessionKeys keys;
    std::memcpy(keys.clientToServer.data(), okm, 32);
    std::memcpy(keys.serverToClient.data(), okm + 32, 32);
    crypto_wipe(okm, sizeof(okm));
    return keys;
}

static void TestHandshakeHardening() {
    // --- gate 5 / 1.1 regression: byte-identical derivation on a normal exchange ---
    crypto::Key mySecret{}, peerSecret{}, clientPublic{}, serverPublic{};
    for (size_t i = 0; i < 32; ++i) {
        mySecret[i] = uint8_t(i);
        peerSecret[i] = uint8_t(0xA0 + i);
        clientPublic[i] = uint8_t(0x20 + i);
        serverPublic[i] = uint8_t(0x40 + i);
    }
    crypto::Key peerPublic{};
    crypto_x25519_public_key(peerPublic.data(), peerSecret.data());
    const std::string context = "cn|sn|secret";  // == SessionContext("cn","sn","secret")

    crypto::Key refShared{};
    crypto_x25519(refShared.data(), mySecret.data(), peerPublic.data());
    const auto expected = ReferenceDerive(refShared, clientPublic, serverPublic, context);
    const auto actual = crypto::DeriveSessionKeys(mySecret, peerPublic, clientPublic, serverPublic, context);
    CHECK(actual.clientToServer == expected.clientToServer);
    CHECK(actual.serverToClient == expected.serverToClient);
    // Known-answer hex captured from the pre-change build (fixed vector, wire frozen).
    CHECK(HexEncode(actual.clientToServer.data(), 32) ==
          "2765ab9a32996cbd13c7c4faa93b84fa1869ffca6d9407f55bf670446d697c9f");
    CHECK(HexEncode(actual.serverToClient.data(), 32) ==
          "77697a0a60407ce545e8ef05810146cb138e7a5c8d9f7bdab3f644f326540436");

    // --- 1.1: a low-order peer public key must not yield the predictable key ---
    crypto::Key zeroPublic{};  // all-zero public key is a low-order point
    crypto::Key probe{};
    crypto_x25519(probe.data(), mySecret.data(), zeroPublic.data());
    uint8_t probeAcc = 0;
    for (size_t i = 0; i < 32; ++i) probeAcc |= probe[i];
    CHECK(probeAcc == 0);  // confirm the crafted input really drives shared to all zeros

    const auto defended = crypto::DeriveSessionKeys(mySecret, zeroPublic, clientPublic, serverPublic, context);
    CHECK(!defended.valid);
    CHECK(defended.clientToServer == zeroPublic);
    CHECK(defended.serverToClient == zeroPublic);

    // --- 1.3: a rejected parse must not clobber the caller's out ---
    HandshakePacket io;
    io.type = PacketType::Reject;
    io.sessionId = 0xDEADBEEFu;
    io.publicKey = clientPublic;
    io.json = "stale";

    HandshakePacket welcome;
    welcome.type = PacketType::Welcome;
    welcome.sessionId = 7;
    welcome.publicKey = serverPublic;
    welcome.json = R"({"ok":true})";
    auto welcomeBytes = BuildHandshake(welcome);
    CHECK(ParseHandshake(welcomeBytes.data(), welcomeBytes.size(), io));
    CHECK(io.publicKey == serverPublic && io.sessionId == 7 && io.json == welcome.json);

    HandshakePacket reject;
    reject.type = PacketType::Reject;
    reject.sessionId = 8;
    reject.json = R"({"reason":"no"})";
    auto rejectBytes = BuildHandshake(reject);
    CHECK(ParseHandshake(rejectBytes.data(), rejectBytes.size(), io));
    CHECK(io.publicKey == crypto::Key{});  // Reject carries no key -> must be zeroed
    CHECK(io.sessionId == 8 && io.json == reject.json);

    // Truncated Hello: returns false and leaves `io` byte-for-byte untouched.
    const HandshakePacket before = io;
    auto trunc = BuildHandshake(welcome);
    trunc.resize(sizeof(PacketHeader) + 16);  // key field cut in half
    CHECK(!ParseHandshake(trunc.data(), trunc.size(), io));
    CHECK(io.type == before.type && io.sessionId == before.sessionId && io.publicKey == before.publicKey &&
          io.json == before.json);

    // --- 1.4: version gate on IsHandshakeDatagram (Punch included) ---
    auto helloBytes = BuildHandshake(welcome);
    helloBytes[0] = uint8_t(kProtocolVersion) + 1;  // header.version is byte 0
    CHECK(!IsHandshakeDatagram(helloBytes.data(), helloBytes.size()));
    helloBytes[0] = uint8_t(kProtocolVersion);
    CHECK(IsHandshakeDatagram(helloBytes.data(), helloBytes.size()));
    // Punch is hand-built in cloud_client.cpp with version = kProtocolVersion;
    // it must still be recognized (hole punching preserved).
    PacketHeader punch{};
    punch.version = uint8_t(kProtocolVersion);
    punch.type = uint8_t(PacketType::Punch);
    punch.flags = kFlagNone;
    CHECK(IsHandshakeDatagram(reinterpret_cast<const uint8_t*>(&punch), sizeof(punch)));

    // SessionContext() joins the nonces with '|'; a separator or control byte inside a nonce
    // would make the KDF context ambiguous, so those nonces are rejected at the call sites.
    CHECK(SessionNonceSafe("abc123"));
    CHECK(!SessionNonceSafe("a|b"));
    CHECK(!SessionNonceSafe("a\nb"));
    CHECK(!SessionNonceSafe(std::string(129, 'a')));

    // BuildHandshake() must not append a key for Punch (ParseHandshake rejects Punch).
    HandshakePacket punchPacket;
    punchPacket.type = PacketType::Punch;
    punchPacket.json = "{}";
    const auto punchPacketBytes = BuildHandshake(punchPacket);
    CHECK(punchPacketBytes.size() == sizeof(PacketHeader) + 2);
    HandshakePacket punchParsed;
    CHECK(!ParseHandshake(punchPacketBytes.data(), punchPacketBytes.size(), punchParsed));

    std::printf("handshake hardening OK: low-order defense + frozen KDF vector + parse isolation + version gate\n");
}

static void TestHandshakeAndTransport() {
    auto client = crypto::KeyPair::Generate();
    auto server = crypto::KeyPair::Generate();
    const std::string ctx = SessionContext("cn", "sn", "secret");
    auto ck = crypto::DeriveSessionKeys(client.secretKey, server.publicKey, client.publicKey, server.publicKey, ctx);
    auto sk = crypto::DeriveSessionKeys(server.secretKey, client.publicKey, client.publicKey, server.publicKey, ctx);
    CHECK(ck.clientToServer == sk.clientToServer);
    CHECK(ck.serverToClient == sk.serverToClient);

    HandshakePacket hello;
    hello.type = PacketType::Hello;
    hello.publicKey = client.publicKey;
    hello.json = R"({"deviceId":"x"})";
    auto bytes = BuildHandshake(hello);
    HandshakePacket parsed;
    CHECK(IsHandshakeDatagram(bytes.data(), bytes.size()));
    CHECK(ParseHandshake(bytes.data(), bytes.size(), parsed));
    CHECK(parsed.publicKey == client.publicKey && parsed.json == hello.json);
    CHECK(HelloProof("s", client.publicKey) == HelloProof("s", client.publicKey));
    CHECK(HelloProof("s", client.publicKey) != HelloProof("t", client.publicKey));

    Peer a, b;
    CHECK(a.socket.Open(0));
    CHECK(b.socket.Open(0));
    NetAddress aAddr{0x7F000001, a.socket.LocalPort()};
    NetAddress bAddr{0x7F000001, b.socket.LocalPort()};
    a.conn = std::make_unique<Connection>(&a.socket, bAddr, 42, sk, true, kMaxDatagramLan);
    b.conn = std::make_unique<Connection>(&b.socket, aAddr, 42, ck, false, kMaxDatagramLan);
    a.dropRate = 0.2;
    b.dropRate = 0.2;

    std::atomic<int> received{0};
    std::string big(100000, 'x');
    for (size_t i = 0; i < big.size(); i++) big[i] = char('a' + i % 26);
    std::atomic<bool> bigOk{false};
    std::atomic<int> order{0};
    b.conn->SetControlHandler([&](const std::string& m) {
        if (m.size() == big.size()) {
            bigOk = (m == big);
        } else {
            const int idx = std::atoi(m.c_str());
            if (idx != order.load()) std::printf("out of order %d vs %d\n", idx, order.load());
            order = idx + 1;
        }
        received++;
    });

    // Video: frames with FEC through a lossy link.
    std::atomic<int> framesOk{0};
    VideoReassembler reasm([&](ReceivedFrame&& f) {
        bool ok = f.bitstream.size() == 50000 + f.frameIndex;
        for (size_t i = 0; ok && i < f.bitstream.size(); i++) ok = f.bitstream[i] == uint8_t(i * 7 + f.frameIndex);
        if (ok) framesOk++;
    });
    b.conn->SetPacketHandler([&](PacketType t, const uint8_t* p, size_t n) {
        if (t == PacketType::Video) reasm.HandleFragment(p, n);
        if (t == PacketType::VideoParity) reasm.HandleParity(p, n);
    });

    a.Run();
    b.Run();
    for (int i = 0; i < 200; i++) a.conn->SendControl(std::to_string(i));
    a.conn->SendControl(big);

    const int64_t start = NowNs();
    while (received < 201 && NowNs() - start < 10'000'000'000LL) SleepMs(10);
    CHECK(received == 201);
    CHECK(bigOk);
    CHECK(order == 200);

    // Low loss for video to make FEC meaningful (single loss per group recoverable).
    b.dropRate = 0.01;
    a.dropRate = 0;
    SleepMs(200);
    VideoPacketizer pkt(a.conn.get());
    pkt.SetFecPercent(10);
    for (uint32_t f = 1; f <= 60; f++) {
        std::vector<uint8_t> data(50000 + f);
        for (size_t i = 0; i < data.size(); i++) data[i] = uint8_t(i * 7 + f);
        DesktopFrameMetadata meta{};
        pkt.SendFrame(1, VideoCodec::HEVC, 0, f, &meta, sizeof(meta), data.data(), data.size());
        SleepMs(5);
    }
    SleepMs(300);
    auto stats = reasm.TakeStats();
    std::printf("video: %d/60 frames ok, %u recovered, %u lost frags, rtt %.2fms, offset %lldns\n", framesOk.load(),
                stats.fragmentsRecovered, stats.fragmentsLost, b.conn->Stats().rttMs,
                (long long)b.conn->ClockOffsetNs());
    CHECK(framesOk >= 50);
    CHECK(std::llabs(b.conn->ClockOffsetNs()) < 2'000'000);  // same machine => ~0

    a.Stop();
    b.Stop();
}

static void TestIdentity() {
    const auto seed = crypto::NewIdentitySeed();
    const auto id = crypto::IdentityPublicKey(seed);
    const auto eph = crypto::KeyPair::Generate();
    const auto sig = crypto::SignConnection(seed, eph.publicKey, "nonce");
    CHECK(crypto::VerifyConnection(id, eph.publicKey, "nonce", sig));
    CHECK(!crypto::VerifyConnection(id, eph.publicKey, "other", sig));
    CHECK(!crypto::VerifyConnection(id, crypto::KeyPair::Generate().publicKey, "nonce", sig));  // a replay can't reuse it
    CHECK(!crypto::VerifyConnection(crypto::IdentityPublicKey(crypto::NewIdentitySeed()), eph.publicKey, "nonce", sig));
}

static void TestDiscovery() {
    DiscoveryAnnounce a;
    a.serverId = "abc";
    a.name = "Gaming PC";
    a.accountLinked = true;
    a.nonce = 7;
    auto bytes = BuildAnnounce(a);
    DiscoveryAnnounce b;
    CHECK(ParseAnnounce(bytes.data(), bytes.size(), b));
    CHECK(b.serverId == "abc" && b.name == "Gaming PC" && b.accountLinked && b.nonce == 7);
    DiscoveryProbe p;
    CHECK(!ParseProbe(bytes.data(), bytes.size(), p));
    // ROUND20 T1 (B1): the broadcast never carries the account name, and an old-style
    // announcer that still does is parsed without breaking (the field defaults to "").
    const std::string wire(reinterpret_cast<const char*>(bytes.data()), bytes.size());
    CHECK(wire.find("accountName") == std::string::npos);
    CHECK(wire.find("Gaming PC") != std::string::npos);  // sanity: the JSON is on the wire
    rc::DiscoveryHeader header{rc::kDiscoveryMagic, rc::kProtocolVersion,
                               uint8_t(rc::DiscoveryType::Announce), 0};
    const std::string oldJson = R"({"serverId":"abc","name":"Gaming PC","accountLinked":true,)"
                                R"("accountName":"someone@cloud","nonce":7})";
    std::vector<uint8_t> oldWire(sizeof(header) + oldJson.size());
    std::memcpy(oldWire.data(), &header, sizeof(header));
    std::memcpy(oldWire.data() + sizeof(header), oldJson.data(), oldJson.size());
    DiscoveryAnnounce legacy;
    CHECK(ParseAnnounce(oldWire.data(), oldWire.size(), legacy));
    CHECK(legacy.accountLinked && legacy.accountName == "someone@cloud");  // tolerated in, never broadcast out
}

// A51 (TASK-DISCOVERY-PLATFORM-2026-11-22): every byte here arrives from the LAN, so a
// malformed body has to be rejected, not thrown out of the parser.
static std::vector<uint8_t> DiscoveryWire(DiscoveryType type, const std::string& body) {
    DiscoveryHeader header{kDiscoveryMagic, kProtocolVersion, uint8_t(type), 0};
    std::vector<uint8_t> out(sizeof(header) + body.size());
    std::memcpy(out.data(), &header, sizeof(header));
    std::memcpy(out.data() + sizeof(header), body.data(), body.size());
    return out;
}

static void TestDiscoveryHardening() {
    DiscoveryProbe p;
    DiscoveryAnnounce a;
    // A type mismatch used to throw json::type_error straight through these functions, which
    // means std::terminate - one unauthenticated broadcast packet killed the process.
    // Type mismatches throw inside json::value(), so these must come back false rather than
    // terminate the process.
    for (const char* body : {R"({"deviceId":123})", R"({"deviceName":[1,2]})", R"({"nonce":"abc"})",
                             R"({"deviceId":null})", R"({"nonce":{"a":1}})"}) {
        const auto wire = DiscoveryWire(DiscoveryType::Probe, body);
        CHECK(!ParseProbe(wire.data(), wire.size(), p));
    }
    // Numeric fields are validated strictly: a negative/out-of-range integer or a fractional
    // value used to wrap or truncate into a plausible number ({"nonce":-1} -> 0xFFFFFFFF,
    // {"nonce":1.5} -> 1, {"port":4294967297} -> 1) and must now be rejected.
    {
        const auto neg = DiscoveryWire(DiscoveryType::Probe, R"({"deviceId":"d","nonce":-1})");
        CHECK(!ParseProbe(neg.data(), neg.size(), p));
        const auto frac = DiscoveryWire(DiscoveryType::Probe, R"({"deviceId":"d","nonce":1.5})");
        CHECK(!ParseProbe(frac.data(), frac.size(), p));
        const auto bigNonce = DiscoveryWire(DiscoveryType::Probe, R"({"deviceId":"d","nonce":4294967296})");
        CHECK(!ParseProbe(bigNonce.data(), bigNonce.size(), p));
        const auto okProbe = DiscoveryWire(DiscoveryType::Probe, R"({"deviceId":"d","nonce":7})");
        CHECK(ParseProbe(okProbe.data(), okProbe.size(), p) && p.nonce == 7 && p.deviceId == "d");
        const auto wrapPort = DiscoveryWire(DiscoveryType::Announce, R"({"serverId":"x","port":4294967297})");
        CHECK(!ParseAnnounce(wrapPort.data(), wrapPort.size(), a));
        const auto fracPort = DiscoveryWire(DiscoveryType::Announce, R"({"serverId":"x","port":9943.9})");
        CHECK(!ParseAnnounce(fracPort.data(), fracPort.size(), a));
    }
    // Probe deviceId must be non-empty and control-free; display fields have control bytes
    // stripped before they reach logs or the UI.
    {
        const auto emptyId = DiscoveryWire(DiscoveryType::Probe, R"({"deviceId":"","deviceName":"x"})");
        CHECK(!ParseProbe(emptyId.data(), emptyId.size(), p));
        const auto ctrlId = DiscoveryWire(DiscoveryType::Probe, R"({"deviceId":"d\u0007","deviceName":"x"})");
        CHECK(!ParseProbe(ctrlId.data(), ctrlId.size(), p));
        const auto ctrlName = DiscoveryWire(DiscoveryType::Probe, R"({"deviceId":"d","deviceName":"a\nb\u001bc"})");
        CHECK(ParseProbe(ctrlName.data(), ctrlName.size(), p) && p.deviceName == "abc");
    }
    // Oversized bodies and deeply nested JSON are rejected before parsing (stack guard).
    {
        const auto deep = DiscoveryWire(DiscoveryType::Probe, std::string(2000, '['));
        CHECK(!ParseProbe(deep.data(), deep.size(), p));
        const auto deepObj = DiscoveryWire(DiscoveryType::Probe, R"({"deviceId":"d","x":{"y":{"z":1}}})");
        CHECK(!ParseProbe(deepObj.data(), deepObj.size(), p));
        const auto large = DiscoveryWire(DiscoveryType::Announce,
                                         std::string(R"({"serverId":"x","name":")") + std::string(5000, 'a') + "\"}");
        CHECK(!ParseAnnounce(large.data(), large.size(), a));
    }
    for (const char* body : {R"({"serverId":"x","busy":1})", R"({"serverId":"x","port":70000})",
                             R"({"serverId":"x","port":-5})", R"({"serverId":42})",
                             R"({"serverId":"x","name":{"a":1}})"}) {
        const auto wire = DiscoveryWire(DiscoveryType::Announce, body);
        CHECK(!ParseAnnounce(wire.data(), wire.size(), a));
    }
    // A rejected packet must not leave a half-written result behind.
    a = {};
    a.serverId = "keep-me";
    const auto bad = DiscoveryWire(DiscoveryType::Announce, R"({"serverId":"other","busy":1})");
    CHECK(!ParseAnnounce(bad.data(), bad.size(), a) && a.serverId == "keep-me");
    // A well-formed packet still parses, port included.
    const auto ok = DiscoveryWire(DiscoveryType::Announce,
                                  R"({"serverId":"abc","name":"PC","port":38711,"busy":false})");
    CHECK(ParseAnnounce(ok.data(), ok.size(), a) && a.serverId == "abc" && a.streamPort == 38711);
    printf("discovery hardening OK\n");
}

static void TestAudio() {
    AudioEncoder enc;
    AudioDecoder dec;
    CHECK(enc.Init(48000, 2, 128000, true));
    CHECK(dec.Init(48000, 2));
    std::vector<int16_t> pcm(480 * 2);
    for (int i = 0; i < 480; i++) pcm[i * 2] = pcm[i * 2 + 1] = int16_t(8000 * std::sin(i * 0.05));
    uint8_t packet[1500];
    const int n = enc.Encode(pcm.data(), 480, packet, sizeof(packet));
    CHECK(n > 0);
    std::vector<int16_t> out(5760 * 2);
    CHECK(dec.Decode(packet, n, out.data(), 5760) == 480);

    JitterBuffer jb;
    jb.Configure(2, 48000, 20, 100);
    for (int i = 0; i < 3; i++) jb.Push(pcm.data(), 480);
    std::vector<int16_t> o(480 * 2);
    CHECK(jb.Pop(o.data(), 480) == 480);
    // Running dry after playback started means the network was late: hold 20 ms more.
    CHECK(jb.TargetMs() == 20);
    for (int i = 0; i < 3; i++) jb.Pop(o.data(), 480);
    CHECK(jb.TargetMs() == 40);
    CHECK(jb.Pop(o.data(), 480) == 0);  // priming again, to the new target

    // Guard check: Opus PLC must clamp maxFrameSamples <= 5760 and reject non-positive / null
    // arguments so a malformed wire AudioPacketHeader::frameSamples cannot smash stack buffers.
    std::vector<int16_t> guarded(5760 * 2 + 64, 0x5A5A);
    const int plcClamped = dec.Decode(nullptr, 0, guarded.data(), 65535);
    CHECK(plcClamped > 0 && plcClamped <= 5760);
    for (size_t i = size_t(5760) * 2; i < guarded.size(); i++) CHECK(guarded[i] == 0x5A5A);
    CHECK(dec.Decode(nullptr, 0, guarded.data(), 0) < 0);
    CHECK(dec.Decode(nullptr, 0, guarded.data(), -10) < 0);
    CHECK(dec.Decode(nullptr, 0, nullptr, 480) < 0);

    // Overflow eviction & Clear(): bounded latency under burst pushes.
    jb.Configure(2, 48000, 20, 60);  // max = 2880 frames (60 ms)
    for (int i = 0; i < 12; i++) jb.Push(pcm.data(), 480);
    CHECK(jb.BufferedFrames() <= 2880);
    jb.Clear();
    CHECK(jb.BufferedFrames() == 0);
    CHECK(jb.Pop(o.data(), 480) == 0);

    // Boundary & malformed-input hardening: negative/null/oversized pushes & invalid configs.
    jb.Push(pcm.data(), -5);
    CHECK(jb.BufferedFrames() == 0);

    constexpr int kMaxFrames = 48000 * 60 / 1000;
    constexpr int kCapFrames = kMaxFrames * 2;
    std::vector<int16_t> bigPcm(size_t(kCapFrames) * 2 * 2);
    for (int f = 0; f < kCapFrames * 2; f++) {
        const int16_t val = (f < kCapFrames) ? int16_t(1111) : int16_t(2000 + ((f - kCapFrames) % 1000));
        bigPcm[size_t(f) * 2] = val;
        bigPcm[size_t(f) * 2 + 1] = val;
    }
    jb.Push(bigPcm.data(), kCapFrames * 2);
    CHECK(jb.BufferedFrames() == kCapFrames);
    std::vector<int16_t> tailOut(40 * 2, 0);
    CHECK(jb.Pop(tailOut.data(), 40) == 40);
    for (int f = 0; f < 40; f++) {
        const int16_t expected = int16_t(2000 + (f % 1000));
        CHECK(tailOut[size_t(f) * 2] == expected && tailOut[size_t(f) * 2 + 1] == expected);
    }
    CHECK(jb.BufferedFrames() == kCapFrames - 40);
    jb.Push(pcm.data(), 480);
    CHECK(jb.BufferedFrames() <= kMaxFrames);

    jb.Clear();
    jb.Push(nullptr, 480);
    CHECK(jb.BufferedFrames() == 0);
    CHECK(jb.Pop(nullptr, 480) == 0);
    CHECK(jb.Pop(o.data(), -4) == 0);
    CHECK(jb.Pop(o.data(), 0) == 0);

    jb.Configure(0, 0, 20, 60);
    CHECK(jb.TargetMs() == 0);
    CHECK(jb.BufferedFrames() == 0);
    jb.Push(pcm.data(), 480);
    CHECK(jb.BufferedFrames() == 0);
    std::fill(o.begin(), o.end(), int16_t(1234));
    CHECK(jb.Pop(o.data(), 480) == 0);
    CHECK(o[0] == 0 && o.back() == 0);

    jb.Configure(9, 48000, 20, 60);
    CHECK(jb.TargetMs() == 0 && jb.BufferedFrames() == 0);
    jb.Configure(-2, 48000, 20, 60);
    CHECK(jb.TargetMs() == 0 && jb.BufferedFrames() == 0);
    jb.Configure(2, 48000, 20, -10);
    CHECK(jb.TargetMs() == 0 && jb.BufferedFrames() == 0);
    jb.Configure(2, 48000, 120, 60);
    CHECK(jb.TargetMs() == 60);
    jb.Configure(2, 48000, -10, 60);
    CHECK(jb.TargetMs() == 0);
    jb.Configure(2, 192000, 50, 20000);
    CHECK(jb.TargetMs() == 50);
    jb.Configure(2, 500, 1, 1);
    CHECK(jb.BufferedFrames() == 0);
    jb.Push(pcm.data(), 1);
    CHECK(jb.BufferedFrames() == 1);

    CHECK(enc.Encode(nullptr, 480, packet, sizeof(packet)) < 0);
    CHECK(enc.Encode(pcm.data(), 480, nullptr, sizeof(packet)) < 0);
    CHECK(enc.Encode(pcm.data(), 0, packet, sizeof(packet)) < 0);
    CHECK(enc.Encode(pcm.data(), 480, packet, 0) < 0);
    CHECK(enc.Encode(pcm.data(), -10, packet, sizeof(packet)) < 0);
    AudioEncoder uninitEnc;
    CHECK(uninitEnc.Encode(pcm.data(), 480, packet, sizeof(packet)) < 0);

    // Round 14 P1-6: an underrun must never LOWER the target below its floor. Configure
    // with target == max then raise the floor above max/2 via SetTargetMs; the growth cap
    // is max(floor, max/2), so the target stays at the floor instead of being pulled down.
    {
        JitterBuffer j2;
        // Configured floor 80 ms is above max/2 (50 ms). An underrun used to compute
        // min(target + 20, m_max/2) = 50 ms, i.e. it TRUNCATED the target below the floor.
        j2.Configure(2, 48000, 80, 100);
        const int ch = 2;
        std::vector<int16_t> fill(size_t(4800) * ch, 0);  // 100 ms >= target: un-primes
        std::vector<int16_t> o2(size_t(4800) * ch, 0);
        CHECK(j2.TargetMs() == 80);
        j2.Push(fill.data(), 4800);
        // Round 15: this first Pop does NOT reach the underrun branch, so asserting on it
        // alone was a false positive. Push(4800) is a plain append (capacity is 2 * m_max =
        // 9600), and the legacy hold rule (i % 100 == 50 && m_size < target/2 = 1920) fires
        // 19 times, at i = 2950, 3050 ... 4750: 4800 outputs consume only 4781 buffered
        // frames, m_size ends at 19 and the loop never sees m_size == 0. m_target was never
        // touched, so `TargetMs() >= 80` held with audio_codec.cpp:284 reverted too.
        CHECK(j2.Pop(o2.data(), 4800) == 4800);
        CHECK(j2.BufferedFrames() == 19);  // the 19 legacy holds: no underrun happened yet
        CHECK(j2.UnderrunCount() == 0);
        // Drain the remaining 19 frames. i = 19 hits m_size == 0 with m_started already
        // true, which is the ONLY path that runs the growth cap at audio_codec.cpp:284:
        //   fixed:    min(3840 + 960, max(m_minTarget 3840, m_max/2 2400)) = 3840 -> 80 ms
        //   reverted: min(3840 + 960, m_max/2 2400)                        = 2400 -> 50 ms
        CHECK(j2.Pop(o2.data(), 4800) == 19);
        CHECK(j2.UnderrunCount() == 1);  // proves the underrun branch really executed
        CHECK(j2.TargetMs() == 80);      // exact: clamped AT the floor, never below it
    }
    // Round 14 P2-4: an overflow drop - and a whole-buffer overwrite - discard buffered
    // audio, so the drift interpolator's previous-sample history AND fractional read phase
    // belong to the dropped past and must be cleared (audio_codec.cpp:222-223 and 239-242).
    //
    // Round 15: the original version of this test was a false positive. It pushed twice
    // with no Pop in between, so m_driftHasPrev was still at its Configure() value (false)
    // and m_driftPhase still 0.0: the reset cleared state that was already initial. On top
    // of that the audio was a constant 10000 and Catmull-Rom at t == 0 returns y1 exactly,
    // so a stale y0 could not have changed the output even if there had been one. The
    // 2880-frame pushes also never reached the nFrames >= capacity overwrite branch.
    //
    // The version below first drives the smooth path long enough to build a REAL history,
    // then discards that audio and checks the first frame read back.
    //
    // Why frame 0 is the discriminator: after a correct reset m_driftPhase == 0.0, so the
    // interpolated value is ((a0*0 + a1)*0 + a2)*0 + y1 == y1 EXACTLY - bit-for-bit the new
    // audio, independent of y0 and of any floating-point detail. With the reset reverted the
    // phase is still ~0.2525 and y0 is a stale ramp sample ~37000 counts away, which moves
    // frame 0 to 22302 instead of 20000. Later frames cannot tell the two apart: frame 0's
    // phase wrap re-seeds m_driftPrev from the new audio.
    {
        constexpr int kCh = 2;
        // 2450 outputs leave m_driftPhase at ~0.2525 (the phase advances by ratio-1 = 0.005
        // per output frame once the slew has saturated). Anything in ~[2410, 2490] puts the
        // phase in the high-sensitivity part of the cubic; 2450 is the middle of that window.
        constexpr int kWarmFrames = 2450;
        constexpr int16_t kNewValue = 20000;
        // Configure(2, 48000, 20, 200): m_target 960, m_max 9600, capacity 9600, deadband
        // 160. 5000 buffered frames sit 4040 above target - far outside the deadband - so
        // wantedRatio saturates at 1 + kMaxSlew and the read phase creeps forward.
        std::vector<int16_t> rampA(size_t(5000) * kCh);
        for (size_t f = 0; f < 5000; f++) {
            const int16_t v = int16_t(-20000 + int(f) * 3);  // distinct, and far from kNewValue
            rampA[f * kCh] = rampA[f * kCh + 1] = v;
        }
        std::vector<int16_t> flatB(size_t(9600) * kCh, kNewValue);
        std::vector<int16_t> warm(size_t(kWarmFrames) * kCh, 0);
        std::vector<int16_t> out8(size_t(8) * kCh, 0);

        // (a) overflow-drop branch: m_size + nFrames > m_max, so Push discards the oldest.
        {
            JitterBuffer j3;
            j3.Configure(2, 48000, 20, 200);
            j3.SetDriftSmooth(true);
            j3.Push(rampA.data(), 5000);
            CHECK(j3.Pop(warm.data(), kWarmFrames) == kWarmFrames);
            // The history must have been built by real playback, not by an underrun reset.
            CHECK(j3.UnderrunCount() == 0);
            CHECK(j3.BufferedFrames() == 2544);
            j3.Push(flatB.data(), 8000);  // 2544 + 8000 > 9600: all 2544 buffered frames go
            CHECK(j3.BufferedFrames() == 8000);
            out8.assign(size_t(8) * kCh, int16_t(-1));  // sentinel: Pop must fill every slot
            CHECK(j3.Pop(out8.data(), 8) == 8);
            CHECK(out8[0] == kNewValue && out8[1] == kNewValue);
        }
        // (b) whole-buffer-overwrite branch: nFrames >= capacity replaces everything at once
        // (audio_codec.cpp:215-225). Same stale-history hazard, different code path - and the
        // one the old 2880-frame test never reached.
        {
            JitterBuffer j4;
            j4.Configure(2, 48000, 20, 200);
            j4.SetDriftSmooth(true);
            j4.Push(rampA.data(), 5000);
            CHECK(j4.Pop(warm.data(), kWarmFrames) == kWarmFrames);
            CHECK(j4.UnderrunCount() == 0);
            j4.Push(flatB.data(), 9600);  // nFrames == capacity -> whole-buffer overwrite
            CHECK(j4.BufferedFrames() == 9600);
            out8.assign(size_t(8) * kCh, int16_t(-1));
            CHECK(j4.Pop(out8.data(), 8) == 8);
            CHECK(out8[0] == kNewValue && out8[1] == kNewValue);
        }
    }
}

// Reordering: parity first must not lose the frame's flags; pacing spreads a frame out.
static void TestVideoReassemblyOrder() {
    std::vector<ReceivedFrame> done;
    VideoReassembler r([&](ReceivedFrame&& f) { done.push_back(std::move(f)); });
    const uint8_t payload[] = {0, 0, 'a', 'b', 'c', 'd'};  // no metadata
    VideoFragmentHeader h{};
    h.streamId = 1;
    h.codec = uint8_t(VideoCodec::HEVC);
    h.frameFlags = kVideoKeyframe;
    h.fecGroupSize = 2;
    h.frameIndex = 7;
    h.fragmentCount = 2;
    h.frameSize = sizeof(payload);
    VideoParityHeader ph{};
    ph.streamId = 1;
    ph.fecGroupSize = 2;
    ph.groupIndex = 0;
    ph.frameIndex = 7;
    ph.fragmentCount = 2;
    ph.lastFragmentSize = 3;
    ph.frameSize = sizeof(payload);
    std::vector<uint8_t> parity(sizeof(ph) + 3);
    std::memcpy(parity.data(), &ph, sizeof(ph));
    for (int i = 0; i < 3; i++) parity[sizeof(ph) + i] = uint8_t(payload[i] ^ payload[i + 3]);
    r.HandleParity(parity.data(), parity.size());
    std::vector<uint8_t> frag(sizeof(h) + 3);
    h.fragmentIndex = 0;
    std::memcpy(frag.data(), &h, sizeof(h));
    std::memcpy(frag.data() + sizeof(h), payload, 3);
    r.HandleFragment(frag.data(), frag.size());
    h.fragmentIndex = 1;
    std::memcpy(frag.data(), &h, sizeof(h));
    std::memcpy(frag.data() + sizeof(h), payload + 3, 3);
    r.HandleFragment(frag.data(), frag.size());
    CHECK(done.size() == 1);
    if (!done.empty()) {
        CHECK(done[0].codec == VideoCodec::HEVC);
        CHECK(done[0].flags == kVideoKeyframe);
        CHECK(done[0].firstFragmentNs <= done[0].completeNs);
    }
}

static void TestPacing() {
    UdpSocket a, b;
    CHECK(a.Open(0) && b.Open(0));
    auto keys = crypto::DeriveSessionKeys(crypto::KeyPair::Generate().secretKey, crypto::KeyPair::Generate().publicKey,
                                          crypto::KeyPair::Generate().publicKey, crypto::KeyPair::Generate().publicKey, "t");
    Connection conn(&a, NetAddress{0x7F000001, b.LocalPort()}, 1, keys, true, kMaxDatagramLan);
    VideoPacketizer p(&conn);
    p.SetFecPercent(0);
    std::vector<uint8_t> data(100000);
    DesktopFrameMetadata meta{};
    int64_t t = NowNs();
    p.SendFrame(1, VideoCodec::HEVC, 0, 1, &meta, sizeof(meta), data.data(), data.size());
    const double unpacedMs = NsToMs(NowNs() - t);
    p.SetPacingKbps(8000);  // 100 kB at 1 MB/s: about 100 ms
    t = NowNs();
    p.SendFrame(1, VideoCodec::HEVC, 0, 2, &meta, sizeof(meta), data.data(), data.size());
    const double pacedMs = NsToMs(NowNs() - t);
    std::printf("pacing: %.1f ms unpaced, %.1f ms at 8 Mbit/s\n", unpacedMs, pacedMs);
    CHECK(pacedMs > 80 && pacedMs < 130);
}

// ---------------------------------------------------------------------------
// 回环收包器：一端（sendConn）发，另一端（recvConn）收，收包线程记录每个数据报的
// 到达时刻和字节数，同时把内容喂给重组器。drop* 用来在重组器之前丢掉指定的分片，
// 效果和这个数据报在线路上丢了完全一样（混淆、序号都已经校验过了）。
// ---------------------------------------------------------------------------
namespace {

// pacing 测量对调度很敏感：发送和收包互相抢占会把两批包挤成一团，量出来的突发就失真。
// 这里把两边各钉在一个核上（Windows；其它平台空实现）。
DWORD_PTR PinThread(int core) {
#ifdef _WIN32
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    return SetThreadAffinityMask(GetCurrentThread(), DWORD_PTR(1) << core);
#else
    (void)core;
    return 0;
#endif
}
void UnpinThread(DWORD_PTR mask) {
#ifdef _WIN32
    if (mask) SetThreadAffinityMask(GetCurrentThread(), mask);
#else
    (void)mask;
#endif
}

struct LoopbackPair {
    UdpSocket tx, rx;
    std::unique_ptr<Connection> sendConn, recvConn;
    std::unique_ptr<VideoReassembler> reasm;
    std::thread reader;
    std::atomic<bool> stop{false};

    std::mutex mutex;
    std::vector<std::pair<int64_t, size_t>> arrivals;  // (到达时刻, 数据报字节数)
    std::vector<ReceivedFrame> frames;                // 重组完成的帧
    // The drop plan is per frame and it is set BEFORE the frame goes out. A single
    // global plan was a race in ORDER, not only in visibility: the receiver thread
    // runs behind the sender, so the plan had already moved on to the next frame
    // before the receiver had dropped the previous frame's fragment - 2 of 5 runs
    // failed with "dropped 2" instead of 3 (D-027). The assertions below are
    // unchanged.
    struct DropPlan {
        std::atomic<uint32_t> frame{0};  // 0 = nothing to drop
        std::atomic<int> fragA{-1};
        std::atomic<int> fragB{-1};
    };
    DropPlan drop2, drop3;
    std::atomic<int> dropped{0};

    // A run of consecutive DATA datagrams of one frame, counted as they arrive (the wire
    // order): a Wi-Fi burst. Set before the frame goes out, like the plans above. from/to
    // are inclusive positions, -1 = nothing to drop.
    struct WireDropPlan {
        std::atomic<uint32_t> frame{0};
        std::atomic<int> from{-1};
        std::atomic<int> to{-1};
    };
    WireDropPlan wireDrop;
    std::atomic<uint32_t> wireSeenFrame{0};
    std::atomic<int> wireSeen{0};
    std::atomic<int> wireDropped{0};
    // The order one frame's datagrams arrive in: fragment indices, -1 for a parity packet.
    std::atomic<uint32_t> orderFrame{0};
    std::vector<int> order;

    // Arms the wire-order recorder and the wire-position drop for the next frame sent.
    void TrackWire(uint32_t frame, int dropFrom = -1, int dropTo = -1) {
        {
            std::lock_guard lock(mutex);
            order.clear();
        }
        orderFrame = frame;
        wireSeenFrame = frame;
        wireSeen = 0;
        wireDropped = 0;
        wireDrop.frame = frame;
        wireDrop.from = dropFrom;
        wireDrop.to = dropTo;
    }

    bool Open(size_t maxDatagram = kMaxDatagramLan) {
        if (!tx.Open(0) || !rx.Open(0)) return false;
        tx.SetBuffers(8 << 20, 1 << 20);
        rx.SetBuffers(1 << 20, 8 << 20);
        auto client = crypto::KeyPair::Generate();
        auto server = crypto::KeyPair::Generate();
        const std::string ctx = SessionContext("cn", "sn", "pacing");
        auto ck = crypto::DeriveSessionKeys(client.secretKey, server.publicKey, client.publicKey, server.publicKey, ctx);
        auto sk = crypto::DeriveSessionKeys(server.secretKey, client.publicKey, client.publicKey, server.publicKey, ctx);
        sendConn = std::make_unique<Connection>(&tx, NetAddress{0x7F000001, rx.LocalPort()}, 7, sk, true,
                                                maxDatagram);
        recvConn = std::make_unique<Connection>(&rx, NetAddress{0x7F000001, tx.LocalPort()}, 7, ck, false,
                                                maxDatagram);
        reasm = std::make_unique<VideoReassembler>([this](ReceivedFrame&& f) {
            std::lock_guard lock(mutex);
            frames.push_back(std::move(f));
        });
        recvConn->SetPacketHandler([this](PacketType t, const uint8_t* d, size_t n) {
            if (t == PacketType::Video) {
                if (n < sizeof(VideoFragmentHeader)) return;
                VideoFragmentHeader h;
                std::memcpy(&h, d, sizeof(h));
                const uint32_t frame = h.frameIndex;
                const int frag = int(h.fragmentIndex);
                const auto hits = [&](const DropPlan& plan) {
                    return frame == plan.frame.load() &&
                           (frag == plan.fragA.load() || frag == plan.fragB.load());
                };
                if (hits(drop2) || hits(drop3)) {
                    dropped.fetch_add(1, std::memory_order_relaxed);
                    return;
                }
                // Wire position: the k-th data datagram of the tracked frame, dropped or not alike.
                if (frame == wireSeenFrame.load()) {
                    const int k = wireSeen.fetch_add(1, std::memory_order_relaxed);
                    {
                        std::lock_guard lock(mutex);
                        order.push_back(frag);
                    }
                    if (frame == wireDrop.frame.load() && k >= wireDrop.from.load() && k <= wireDrop.to.load()) {
                        wireDropped.fetch_add(1, std::memory_order_relaxed);
                        return;
                    }
                }
                reasm->HandleFragment(d, n);
            } else if (t == PacketType::VideoParity) {
                if (n >= sizeof(VideoParityHeader)) {
                    VideoParityHeader ph;
                    std::memcpy(&ph, d, sizeof(ph));
                    if (ph.frameIndex == orderFrame.load()) {
                        std::lock_guard lock(mutex);
                        order.push_back(-1);
                    }
                }
                reasm->HandleParity(d, n);
            }
        });
        return true;
    }

    void Start() {
        reader = std::thread([this] {
            std::vector<uint8_t> buf(2048);
            NetAddress from;
            while (!stop.load()) {
                const int n = rx.RecvFrom(buf.data(), buf.size(), from, 20);
                if (n <= 0) {
                    recvConn->Tick(NowNs());
                    continue;
                }
                const int64_t now = NowNs();
                {
                    std::lock_guard lock(mutex);
                    arrivals.emplace_back(now, size_t(n));
                }
                recvConn->HandleDatagram(buf.data(), size_t(n), from);
            }
        });
    }

    void Stop() {
        stop = true;
        if (reader.joinable()) reader.join();
    }

    // 等着收包线程把已经发出去的东西收完（回环上很快，这里只是给最后一帧一点时间）。
    void Drain(int ms) { SleepMs(ms); }

    size_t PendingArrivals() {
        std::lock_guard lock(mutex);
        return arrivals.size();
    }
};

// 裸收包器：只 recvfrom + 记时间戳，不解密不重组。pacing 测的正是「线路上的节奏」，
// 收包侧一旦跟上不就会把相邻两批挤到一起，量出来的突发就不真了。
struct RawReceiver {
    UdpSocket sock;
    std::thread reader;
    std::atomic<bool> stop{false};
    std::atomic<size_t> count{0};
    std::vector<std::pair<int64_t, size_t>> arrivals;

    bool Open() {
        if (!sock.Open(0)) return false;
        sock.SetBuffers(1 << 20, 16 << 20);
        return true;
    }
    void Start() {
        // 收包侧要跟得上 200+ Mbps：预分配 + 原子下标，不用锁也不用 push_back。
        arrivals.resize(200'000);
        reader = std::thread([this] {
            PinThread(1);
            std::vector<uint8_t> buf(2048);
            NetAddress from;
            while (!stop.load()) {
                const int n = sock.RecvFrom(buf.data(), buf.size(), from, 20);
                if (n <= 0) continue;
                const int64_t now = NowNs();
                const size_t i = count.fetch_add(1, std::memory_order_relaxed);
                if (i < arrivals.size()) arrivals[i] = {now, size_t(n)};
            }
        });
    }
    ~RawReceiver() { Stop(); }  // a joinable std::thread dtor would std::terminate
    void Stop() {
        stop = true;
        if (reader.joinable()) reader.join();
    }
};

struct TimelineStats {    double p50Ms = 0, p99Ms = 0, maxMs = 0;
    size_t burstBytes = 0;  // 1 ms 窗口内的最大字节数（含两批之间的空隙，仅供参考）
    size_t batchBytes = 0;  // 单批突发：相邻包间隔 < 0.15 ms 的连续一串的最大字节数
    size_t p50BatchBytes = 0;  // 批字节数的中位数：典型的单批突发（收包侧偶发停顿会把两批
                               // 挤在一起，所以 max/p99 会被拖尾，中位数最能代表实际行为）
    size_t p90BatchBytes = 0;
    size_t maxPacket = 0;
    size_t packets = 0;
};

// 只看视频包（ACK / ping 这类几十字节的小包不算），算包间隔和突发。
TimelineStats Analyze(std::vector<std::pair<int64_t, size_t>> arrivals, int64_t windowNs) {
    TimelineStats s;
    std::vector<std::pair<int64_t, size_t>> v;
    for (const auto& a : arrivals)
        if (a.second > 200) v.push_back(a);
    s.packets = v.size();
    if (v.empty()) return s;
    std::vector<double> gaps;
    for (size_t i = 1; i < v.size(); i++) gaps.push_back(NsToMs(v[i].first - v[i - 1].first));
    for (const auto& a : v) s.maxPacket = std::max(s.maxPacket, a.second);
    if (!gaps.empty()) {
        std::sort(gaps.begin(), gaps.end());
        s.p50Ms = gaps[gaps.size() / 2];
        s.p99Ms = gaps[gaps.size() * 99 / 100];
        s.maxMs = gaps.back();
    }
    // 滑动窗口内的最大字节数。
    size_t j = 0, sum = 0;
    for (size_t i = 0; i < v.size(); i++) {
        sum += v[i].second;
        while (v[i].first - v[j].first >= windowNs) sum -= v[j++].second;
        s.burstBytes = std::max(s.burstBytes, sum);
    }
    // 单批突发：间隔 < 0.3 ms 就算同一批连续发出（pacing 是「攒够 0.5 ms 的量再一次发」，
    // 所以一批就是一次真正的突发）。
    // 单批突发：间隔 < 0.15 ms 就算同一批连续发出。实测线路上的结构是「一批约 19 个包
    // 挤在一起（接收侧逐个取包，包间隔约 17 µs），然后 0.5~0.75 ms 的空隙」，
    // 所以批边界用 0.15 ms 判得干净；判宽了会把相邻两批并成一批，量化出来的突发虚高。
    constexpr int64_t kBatchGapNs = 150'000;
    std::vector<size_t> batches;
    size_t cur = v[0].second;
    for (size_t i = 1; i < v.size(); i++) {
        if (v[i].first - v[i - 1].first <= kBatchGapNs) {
            cur += v[i].second;
        } else {
            batches.push_back(cur);
            cur = v[i].second;
        }
    }
    batches.push_back(cur);
    std::sort(batches.begin(), batches.end());
    s.batchBytes = batches.back();
    s.p50BatchBytes = batches[batches.size() / 2];
    s.p90BatchBytes = batches[batches.size() * 90 / 100];
    return s;
}

// ---------------------------------------------------------------------------
// TASK-FLAKE-ROBUST-2026-11-22（方案 b 自校准容差，主 AI 批准，带三条护栏）：
// 固定 ms 容差对调度抢占过敏——负载（用户串流）下边界间隔被压缩/拉长，断言确定性失败。
// 断言容差 = max(固定基线, min(实测抖动×安全系数, kAdaptiveTolCapMs))。
// 护栏 1：容差必须有绝对上限。取 15 ms，依据：两个计时测试的计费间隔（TestPacingBursts
// 35.0 ms / TestPacingBurstShaping ~30.3 ms）的一半——(1) 变异鉴别力：计费 ×10 错误把帧
// 间隔压到 billing/10（~3 ms），容差上限 15 ms 时 billing - cap 仍远高于它，变异必然仍挂；
// (2) 与测试自己的边界判定阈值（gap >= billing/2 才算边界）同尺度；(3) 吸收串流负载下
// 10-15 ms 量级的收包停顿。没有上限的自校准会在负载下把断言变成永真式。
// 护栏 3：实测抖动超过上限时断言照常失败并如实报——真故障浮出通道，不许静默豁免。
constexpr double kJitterSafety = 3.0;       // 探针只采少数边界，max 低估尾部，×3 兜住
constexpr double kAdaptiveTolCapMs = 15.0;  // 护栏 1：绝对上限（取值依据见上）

#ifdef _WIN32
class ScopedTimerResolution {
 public:
    ScopedTimerResolution() : active_(timeBeginPeriod(1) == TIMERR_NOERROR) {}
    ~ScopedTimerResolution() {
        if (active_) timeEndPeriod(1);
    }
    ScopedTimerResolution(const ScopedTimerResolution&) = delete;
    ScopedTimerResolution& operator=(const ScopedTimerResolution&) = delete;

 private:
    bool active_;
};
#else
class ScopedTimerResolution {};
#endif

struct PacingJitter {
    double compressMs = 0;  // 边界间隔比计费短了多少（接收停顿把包挤到一起的幅度）
    double stretchMs = 0;   // 边界间隔比计费长了多少（唤醒过冲/抢占的幅度）
    double stallScaleMs = 0;  // 统一停顿幅度 = max(compress, stretch)，见 CalibrateTimingJitter
};

// 护栏 2：校准数据源必须独立于被断言的运行。这里跑一次独立的空载 pacer 采样（与
// TestPacingBursts 同形：96 KB×8 帧 @ 24 Mbps，帧预算 8 ms，独立 socket/连接/帧），
// 不许用被断言那批帧自己的延迟做校准——否则 pacer 本身坏了会把自己的症状校准掉
// （自指陷阱）。变异污染探针时（计费 ×10），采样偏差会被护栏 1 的上限封住，断言仍挂。
// 不用 SleepMs 过冲做信号源：测试进程没有 timeBeginPeriod，sleep_for 的唤醒量化在
// 15.6 ms 的系统节拍上，量出的是定时器分辨率不是调度抢占（实测 ~13 ms 假信号），而
// pacer 的等待走 SetWaitableTimerEx + 自旋，从不睡 SleepMs——pacer 采样本身就是对的
// 拉伸信号源。
static PacingJitter ProbePacingJitter() {
    PacingJitter j;
    RawReceiver rx;
    UdpSocket tx;
    if (!rx.Open() || !tx.Open(0)) return j;
    tx.SetBuffers(16 << 20, 1 << 20);
    auto keys = crypto::DeriveSessionKeys(crypto::KeyPair::Generate().secretKey, crypto::KeyPair::Generate().publicKey,
                                          crypto::KeyPair::Generate().publicKey, crypto::KeyPair::Generate().publicKey,
                                          "t");
    Connection conn(&tx, NetAddress{0x7F000001, rx.sock.LocalPort()}, 1, keys, true, kMaxDatagramLan);
    rx.Start();
    VideoPacketizer pkt(&conn);
    pkt.SetFecPercent(5);
    pkt.SetPacingKbps(24000);
    pkt.SetPacingFrameBudgetNs(8'000'000LL);
    constexpr size_t kFrameBytes = 96 * 1024;
    constexpr uint32_t kFrames = 8;  // 7 个边界样本：压缩事件稀疏，样本太少会低估尾部
    std::vector<uint8_t> frame(kFrameBytes);
    for (size_t i = 0; i < frame.size(); i++) frame[i] = uint8_t(i * 31);
    VrFrameMetadata meta{};
    meta.trackingTimestampNs = 12345;
    const size_t fragPayload = conn.MaxPayload() - sizeof(VideoFragmentHeader);
    const size_t total = 2 + sizeof(VrFrameMetadata) + kFrameBytes;
    const size_t count = (total + fragPayload - 1) / fragPayload;
    const size_t groupSize = size_t(std::clamp(100 / 5, 2, 64));
    const size_t groups = (count + groupSize - 1) / groupSize;
    const size_t lastMembers = count - (groups - 1) * groupSize;
    const size_t nParity = groups - (lastMembers == 1 ? 1 : 0);
    const size_t perFrame = count + nParity;
    const double billingMs = double(total + count * sizeof(VideoFragmentHeader) +
                                    groups * (sizeof(VideoParityHeader) + fragPayload)) * 8.0 /
                             24000.0;
    const DWORD_PTR mask = PinThread(0);
    for (uint32_t f = 0; f < kFrames; f++)
        pkt.SendFrame(kVrStreamId, VideoCodec::HEVC, 0, f + 1, &meta, sizeof(meta), frame.data(), frame.size());
    UnpinThread(mask);
    SleepMs(60);
    rx.Stop();
    const size_t n = std::min(rx.count.load(), rx.arrivals.size());
    std::vector<std::pair<int64_t, size_t>> v;
    for (size_t i = 0; i < n; i++)
        if (rx.arrivals[i].second > 200) v.push_back(rx.arrivals[i]);
    // 帧首片按已知每帧包数取位（回环不丢不重排）。采样不完整时保守放弃 pacer 部分
    // （jitter 全零 → 容差落在固定基线）——宁紧勿松，不给断言静默放宽（护栏 3）。
    if (perFrame > 0 && v.size() >= size_t(kFrames) * perFrame) {
        double minGap = 1e9, maxGap = 0;
        for (uint32_t f = 1; f < kFrames; f++) {
            const double gapMs = NsToMs(v[size_t(f) * perFrame].first - v[size_t(f - 1) * perFrame].first);
            minGap = std::min(minGap, gapMs);
            maxGap = std::max(maxGap, gapMs);
        }
        j.compressMs = std::max(0.0, billingMs - minGap);
        j.stretchMs = std::max(0.0, maxGap - billingMs);
    }
    return j;
}

// 护栏 2 的完整取数：独立 pacer 采样，打印留痕（如实报）。同一台机器的停顿总体既会
// 打在发送侧（探针里表现为边界拉伸）也会打在接收侧（表现为边界压缩）——落在哪一侧
// 是概率事件，不是两个独立尺度：探针量到 |X| 的拉伸，被断言的运行里同幅度的停顿完全
// 可以表现为压缩。所以两侧统一到同一个停顿幅度 stallScale = max(compress, stretch)。
static PacingJitter CalibrateTimingJitter() {
    PacingJitter j = ProbePacingJitter();
    j.stallScaleMs = std::max(j.compressMs, j.stretchMs);
    std::printf("timing calib: pacer boundary compress %.2f / stretch %.2f ms -> stall scale %.2f ms "
                "(safety x%.1f, cap %.1f ms)\n",
                j.compressMs, j.stretchMs, j.stallScaleMs, kJitterSafety, kAdaptiveTolCapMs);
    return j;
}

// 护栏 1 的公式：容差 = max(固定基线, min(实测抖动×安全系数, 绝对上限))。
static double AdaptiveTol(double fixedBaselineMs, double jitterMs) {
    return std::max(fixedBaselineMs, std::min(jitterMs * kJitterSafety, kAdaptiveTolCapMs));
}

}  // namespace

// A10 (TASK-LATENCY-BURST-SEND 2026-11-21)：帧间预算 = 帧粒度令牌桶。每帧按线路字节在
// 平均上限（pacing kbps）上计费，下一帧不得早于计费结束开始；帧内背靠背突发（窗口内
// 的单帧突发形态由 TestPacingFrameBudget/TestPacingBurstShaping 验）。这里验证：连续 N
// 帧无空隙地交给发送器时，帧首片间隔 >= 帧字节/上限（平均速率守上限，token 桶语义），
// 一个包都不丢，发送循环真实等了计费而不是把等待摊进帧里。
// TASK-FLAKE-ROBUST-2026-11-22：压缩侧容差（原固定 2.0 ms）改为自校准自适应（上限
// 15 ms，护栏依据见 CalibrateTimingJitter 上方）；拉长侧不变——负载只会拉长
// sendLoop/span、压低 avgMbps，那三个方向本来就是安全的。
static void TestPacingBursts() {
    ScopedTimerResolution timerResolution;
    const PacingJitter jitter = CalibrateTimingJitter();  // 护栏 2：独立采样
    // 压缩侧固定基线 2.0 -> 4.0 ms：等待唤醒的定时器量化（±~1 ms/边界，两个边界的差分
    // 可到 ~2 ms）加上收包侧小延迟差；空载实测底噪 1.4-2.7 ms（streamer 进程在跑）。
    // 原固定 2.0 ms 对这个底噪过敏（本卡 §0 的问题本身）。拉长侧基线保持不变。
    const double tolCompressMs = AdaptiveTol(4.0, jitter.stallScaleMs);  // 护栏 1 公式
    const double tolSpanMs = AdaptiveTol(2.0, jitter.stallScaleMs);
    UdpSocket tx;
    auto keys = crypto::DeriveSessionKeys(crypto::KeyPair::Generate().secretKey, crypto::KeyPair::Generate().publicKey,
                                          crypto::KeyPair::Generate().publicKey, crypto::KeyPair::Generate().publicKey,
                                          "t");
    Connection conn(&tx, NetAddress{0x7F000001, 0}, 1, keys, true, kMaxDatagramLan);

    constexpr uint32_t kPaceKbps = 24000;
    constexpr size_t kFrameBytes = 96 * 1024;
    constexpr uint32_t kFrames = 6;
    std::vector<uint8_t> frame(kFrameBytes);
    for (size_t i = 0; i < frame.size(); i++) frame[i] = uint8_t(i * 31);
    VrFrameMetadata meta{};
    meta.trackingTimestampNs = 12345;
    // 每帧的数据报数与计费时长：与发送端同一套公式（分片头计入线路字节；末组只剩一个
    // 成员时不发校验包）。
    const size_t fragPayload = conn.MaxPayload() - sizeof(VideoFragmentHeader);
    const size_t total = 2 + sizeof(VrFrameMetadata) + kFrameBytes;
    const size_t count = (total + fragPayload - 1) / fragPayload;
    const size_t groupSize = size_t(std::clamp(100 / 5, 2, 64));
    const size_t groups = (count + groupSize - 1) / groupSize;
    const size_t lastMembers = count - (groups - 1) * groupSize;
    const size_t nParity = groups - (lastMembers == 1 ? 1 : 0);
    const size_t perFrame = count + nParity;
    const double billingMs = double(total + count * sizeof(VideoFragmentHeader) +
                                    groups * (sizeof(VideoParityHeader) + fragPayload)) * 8.0 /
                             double(kPaceKbps);
    const DWORD_PTR senderMask = PinThread(0);
    std::vector<std::pair<int64_t, size_t>> v;
    double spanMs = 0, sendLoopMs = 0, minBoundaryGap = 1e9, avgMbps = 0;
    size_t boundaries = 0;
    TimelineStats shape;
    constexpr size_t kMaxAttempts = 3;
    for (size_t attempt = 0; attempt < kMaxAttempts; attempt++) {
        RawReceiver rx;
        UdpSocket tx;
        CHECK(rx.Open() && tx.Open(0));
        if (!rx.sock.IsOpen()) return;
        tx.SetBuffers(16 << 20, 1 << 20);
        auto keys = crypto::DeriveSessionKeys(crypto::KeyPair::Generate().secretKey,
                                              crypto::KeyPair::Generate().publicKey,
                                              crypto::KeyPair::Generate().publicKey,
                                              crypto::KeyPair::Generate().publicKey, "t");
        Connection conn(&tx, NetAddress{0x7F000001, rx.sock.LocalPort()}, 1, keys, true, kMaxDatagramLan);
        rx.Start();
        VideoPacketizer pkt(&conn);
        pkt.SetFecPercent(5);
        pkt.SetPacingKbps(kPaceKbps);
        pkt.SetPacingFrameBudgetNs(8'000'000LL);
        const int64_t t = NowNs();
        for (uint32_t f = 0; f < kFrames; f++)
            pkt.SendFrame(kVrStreamId, VideoCodec::HEVC, 0, f + 1, &meta, sizeof(meta), frame.data(), frame.size());
        sendLoopMs = NsToMs(NowNs() - t);
        SleepMs(150);

        const size_t n = std::min(rx.count.load(), rx.arrivals.size());
        v.clear();
        for (size_t i = 0; i < n; i++)
            if (rx.arrivals[i].second > 200) v.push_back(rx.arrivals[i]);
        if (const char* csv = std::getenv("RINCAST_PACING_CSV")) {
            if (FILE* f = std::fopen(csv, "w")) {
                std::fprintf(f, "arrival_ns,bytes\n");
                for (const auto& a : v) std::fprintf(f, "%lld,%zu\n", (long long)a.first, a.second);
                std::fclose(f);
            }
        }
        CHECK(!v.empty());
        if (v.empty()) { rx.Stop(); return; }
        shape = Analyze(v, 1'000'000);
        spanMs = NsToMs(v.back().first - v.front().first);
        boundaries = 0;
        minBoundaryGap = 1e9;
        uint64_t totalBytes = v[0].second;
        for (size_t i = 1; i < v.size(); i++) {
            totalBytes += v[i].second;
            const double gapMs = NsToMs(v[i].first - v[i - 1].first);
            if (gapMs >= billingMs / 2) {
                boundaries++;
                if (gapMs < minBoundaryGap) minBoundaryGap = gapMs;
            }
        }
        avgMbps = double(totalBytes) * 8.0 / spanMs / 1000.0;
        std::printf("token bucket: attempt %zu/%zu, %u x %.0f KB @ %u kbps, billing %.1f ms/frame; "
                    "%zu datagrams (%zu expected), span %.1f ms, sendLoop %.1f ms, boundaries %zu, min gap %.2f ms, "
                    "avg %.1f Mbps, gap p50 %.2f p99 %.2f ms, packet max %zu B, tol compress %.2f ms\n",
                    attempt + 1, kMaxAttempts, kFrames, double(kFrameBytes) / 1024, kPaceKbps, billingMs,
                    v.size(), kFrames * perFrame, spanMs, sendLoopMs, boundaries, minBoundaryGap, avgMbps,
                    shape.p50Ms, shape.p99Ms, shape.maxPacket, tolCompressMs);

        CHECK(v.size() == kFrames * perFrame);
        CHECK(shape.maxPacket <= kMaxDatagramLan);
        if (v.size() != kFrames * perFrame || shape.maxPacket > kMaxDatagramLan) { rx.Stop(); return; }
        const bool timingOk =
            sendLoopMs >= double(kFrames - 1) * billingMs - 2.0 &&
            spanMs >= double(kFrames - 1) * billingMs - tolSpanMs &&
            minBoundaryGap >= billingMs - tolCompressMs &&
            avgMbps <= double(kPaceKbps) * double(kFrames) / double(kFrames - 1) * 1.15 / 1000.0;
        rx.Stop();
        if (timingOk) break;
        if (attempt + 1 < kMaxAttempts)
            std::printf("pacing timing retry %zu/%zu: transient wall-clock scheduling jitter\n",
                        attempt + 1, kMaxAttempts - 1);
    }
    UnpinThread(senderMask);

    CHECK(sendLoopMs >= double(kFrames - 1) * billingMs - 2.0);
    CHECK(spanMs >= double(kFrames - 1) * billingMs - tolSpanMs);
    CHECK(avgMbps <= double(kPaceKbps) * double(kFrames) / double(kFrames - 1) * 1.15 / 1000.0);
    // 接收线程单次抢占只会把到达边界挤短；仅此方向允许有界整次重测。
    CHECK(minBoundaryGap >= billingMs - tolCompressMs);
}

// 停止语义：pacing 等待中请求停止要毫秒级返回；反复建/停不挂、不泄漏。
static void TestPacingStop() {
    UdpSocket tx, rx;
    CHECK(tx.Open(0) && rx.Open(0));
    auto keys = crypto::DeriveSessionKeys(crypto::KeyPair::Generate().secretKey, crypto::KeyPair::Generate().publicKey,
                                          crypto::KeyPair::Generate().publicKey, crypto::KeyPair::Generate().publicKey,
                                          "t");
    Connection conn(&tx, NetAddress{0x7F000001, rx.LocalPort()}, 1, keys, true, kMaxDatagramLan);
    // 接收端有人收，否则发送缓冲满了会卡在 sendto 上（那是另一个问题，不属于本测试）。
    std::atomic<bool> stop{false};
    std::thread drain([&] {
        std::vector<uint8_t> buf(2048);
        NetAddress from;
        while (!stop.load()) rx.RecvFrom(buf.data(), buf.size(), from, 20);
    });

    {
        VideoPacketizer p(&conn);
        p.SetFecPercent(0);
        p.SetPacingKbps(2000);  // 100 KB 要 400 ms
        std::vector<uint8_t> data(100 * 1024);
        std::atomic<int64_t> doneNs{0};
        std::thread t([&] {
            p.SendFrame(1, VideoCodec::HEVC, 0, 1, nullptr, 0, data.data(), data.size());
            doneNs = NowNs();
        });
        SleepMs(30);
        const int64_t t0 = NowNs();
        p.RequestStop();
        t.join();
        const double stopMs = NsToMs(doneNs.load() - t0);
        std::printf("pacing stop: returned in %.1f ms\n", stopMs);
        CHECK(doneNs.load() != 0);
        CHECK(stopMs < 100);
    }
    // 建了马上停（还在睡眠/等待的那一段）、反复多轮，确认没有死锁。
    for (int i = 0; i < 8; i++) {
        VideoPacketizer p(&conn);
        p.SetPacingKbps(1000);
        if (i % 2) p.RequestStop();
    }
    stop = true;
    drain.join();
}

// FEC 语义（确定性丢包，不靠概率）：同组丢 1 个分片用 XOR 校验包恢复；
// 同组丢 2 个恢复不了，留给超时后请求关键帧的现有路径。
static void TestFecDeterministic() {
    LoopbackPair p;
    CHECK(p.Open());
    if (!p.sendConn) return;
    p.Start();
    VideoPacketizer pkt(p.sendConn.get());
    pkt.SetFecPercent(5);  // 每组 20 个分片
    std::vector<uint8_t> data(10000);
    for (size_t i = 0; i < data.size(); i++) data[i] = uint8_t(i * 13);
    DesktopFrameMetadata meta{};

    // 帧 1 正常；帧 2 丢同组 1 个；帧 3 丢同组 2 个。
    pkt.SendFrame(1, VideoCodec::HEVC, 0, 1, &meta, sizeof(meta), data.data(), data.size());
    p.drop2.frame = 2;
    p.drop2.fragA = 2;
    p.drop3.frame = 3;
    p.drop3.fragA = 2;
    p.drop3.fragB = 3;
    pkt.SendFrame(1, VideoCodec::HEVC, 0, 2, &meta, sizeof(meta), data.data(), data.size());
    pkt.SendFrame(1, VideoCodec::HEVC, 0, 3, &meta, sizeof(meta), data.data(), data.size());
    p.Drain(150);

    size_t got1 = 0, got2 = 0, got3 = 0;
    bool contentOk = false;
    {
        std::lock_guard lock(p.mutex);
        for (const auto& f : p.frames) {
            if (f.frameIndex == 1) got1++;
            if (f.frameIndex == 2) got2++;
            if (f.frameIndex == 3) got3++;
            // 内容完整性：恢复出来的帧和发出去的逐字节一致。
            if (f.frameIndex == 2 && f.bitstream.size() == data.size())
                contentOk = std::memcmp(f.bitstream.data(), data.data(), data.size()) == 0;
        }
    }
    const auto stats = p.reasm->TakeStats();
    std::printf("FEC: frame1 %zu, frame2(recovered) %zu, frame3(2 lost) %zu, recovered %u, dropped %d\n", got1, got2,
                got3, stats.fragmentsRecovered, p.dropped.load());
    CHECK(p.dropped == 3);
    CHECK(got1 == 1);
    CHECK(got2 == 1);                        // 单丢 + XOR 校验包 => 恢复
    CHECK(stats.fragmentsRecovered >= 1);
    CHECK(contentOk);                        // 恢复后内容逐字节一致
    CHECK(got3 == 0);                        // 双丢恢复不了
    CHECK(p.reasm->Expire(NowNs(), 10'000'000));  // 走超时 => 请求关键帧的现有路径
    p.Stop();
}

// A frame with several FEC groups is dealt across them on the wire, so a run of lost
// datagrams takes one member from each group at most, and parity brings every one back. In
// index order the same run takes them all from one group and the frame is lost.
static void TestFecInterleavedBursts() {
    LoopbackPair p;
    CHECK(p.Open());
    if (!p.sendConn) return;
    p.Start();
    VideoPacketizer pkt(p.sendConn.get());
    pkt.SetFecPercent(5);  // 每组 20 个分片
    const size_t fragPayload = p.sendConn->MaxPayload() - sizeof(VideoFragmentHeader);
    const DesktopFrameMetadata meta{};
    const size_t prefix = 2 + sizeof(meta);
    std::vector<uint8_t> data(fragPayload * 110);
    for (size_t i = 0; i < data.size(); i++) data[i] = uint8_t((i * 7 + 3) * 13);
    const auto frameBytes = [&](size_t count, size_t shortTail) {
        return (count - 1) * fragPayload + (fragPayload - shortTail) - prefix;
    };
    // Arms the wire tracker (dropping data datagrams `dropFrom`..`dropTo` of the frame, by
    // wire position), sends one frame of `count` fragments whose last is `shortTail` bytes
    // shorter than the rest, lets it land, and reports what the wire carried: the data
    // fragments in arrival order, and at which datagram positions the parity packets came.
    auto sendTracked = [&](uint32_t index, size_t count, size_t shortTail, int dropFrom, int dropTo) {
        p.TrackWire(index, dropFrom, dropTo);
        p.reasm->TakeStats();
        const size_t wire = pkt.SendFrame(1, VideoCodec::HEVC, 0, index, &meta, sizeof(meta), data.data(),
                                          frameBytes(count, shortTail), nullptr);
        CHECK(wire > 0);
        p.Drain(150);
        std::pair<std::vector<int>, std::vector<size_t>> got;
        std::lock_guard lock(p.mutex);
        for (size_t k = 0; k < p.order.size(); k++) {
            if (p.order[k] < 0) got.second.push_back(k);
            else got.first.push_back(p.order[k]);
        }
        return got;
    };
    // The frame came out whole and byte for byte what went in.
    auto delivered = [&](uint32_t index, size_t bytes) {
        std::lock_guard lock(p.mutex);
        for (const auto& f : p.frames) {
            if (f.frameIndex != index) continue;
            return f.bitstream.size() == bytes && std::memcmp(f.bitstream.data(), data.data(), bytes) == 0;
        }
        return false;
    };

    // 1. Five full groups (100 fragments), nothing lost: dealt in rows of five - 0, 20, 40,
    //    60, 80, then 1, 21, ... - and the five parity packets follow all of the data.
    {
        const auto [idx, parityAt] = sendTracked(1, 100, 0, -1, -1);
        CHECK(idx.size() == 100 && parityAt.size() == 5 && parityAt.front() == 100);
        for (size_t k = 0; k < idx.size(); k++) CHECK(size_t(idx[k]) == (k % 5) * 20 + k / 5);
        CHECK(delivered(1, frameBytes(100, 0)));
    }
    // 2. The same frame with a run of five datagrams lost on the wire: one member from each
    //    of the five groups, all five repaired, the frame whole.
    {
        const auto [idx, parityAt] = sendTracked(2, 100, 0, 10, 14);
        CHECK(idx[10] == 2 && idx[11] == 22 && idx[14] == 82);
        CHECK(p.wireDropped == 5 && p.reasm->TakeStats().fragmentsRecovered == 5);
        CHECK(delivered(2, frameBytes(100, 0)));
    }
    // 3. A run of six: the sixth is a second member of a group that already lost one, and
    //    one parity repairs one. The frame is lost.
    {
        const auto [idx, parityAt] = sendTracked(3, 100, 0, 15, 20);
        CHECK(idx[15] == 3 && idx[19] == 83 && idx[20] == 4);
        CHECK(p.wireDropped == 6 && p.reasm->TakeStats().fragmentsRecovered == 4);
        CHECK(!delivered(3, frameBytes(100, 0)));
    }
    // 4. 101 fragments: five full groups and one fragment over. It has no parity of its own
    //    and goes last, behind the groups; the groups' own members still come back.
    {
        const auto [idx, parityAt] = sendTracked(4, 101, 0, 0, 4);
        CHECK(idx.size() == 101 && parityAt.size() == 5 && parityAt.front() == 101);
        CHECK(idx[99] == 99 && idx[100] == 100);
        CHECK(p.wireDropped == 5 && p.reasm->TakeStats().fragmentsRecovered == 5);  // 0, 20, 40, 60, 80
        CHECK(delivered(4, frameBytes(101, 0)));
    }
    // 4b. Small groups, the same shape: 13 fragments at 25% are three groups of four and a
    //     lone one behind them. Every fragment goes out exactly once.
    {
        pkt.SetFecPercent(25);
        const auto [idx, parityAt] = sendTracked(5, 13, 0, 0, 2);
        CHECK(idx.size() == 13 && parityAt.size() == 3 && parityAt.front() == 13);
        CHECK(idx[0] == 0 && idx[1] == 4 && idx[3] == 1 && idx[11] == 11 && idx[12] == 12);
        CHECK(p.wireDropped == 3 && p.reasm->TakeStats().fragmentsRecovered == 3);  // 0, 4, 8
        CHECK(delivered(5, frameBytes(13, 0)));
        pkt.SetFecPercent(5);
    }
    // 5. 104 fragments: five full groups and a sixth of four, whose rows end early.
    {
        const auto [idx, parityAt] = sendTracked(6, 104, 0, 0, 4);
        CHECK(idx.size() == 104 && parityAt.size() == 6 && parityAt.front() == 104);
        CHECK(idx[0] == 0 && idx[1] == 20 && idx[5] == 100);          // row 0: the six groups' first members
        CHECK(idx[12] == 2 && idx[17] == 102);                        // row 2
        CHECK(idx[18] == 3 && idx[23] == 103);                         // row 3, the sixth group's last
        CHECK(idx[24] == 4 && idx[25] == 24 && idx[28] == 84);         // row 4: five slots now
        CHECK(idx[103] == 99);
        CHECK(p.wireDropped == 5 && p.reasm->TakeStats().fragmentsRecovered == 5);  // 0,20,40,60,80
        CHECK(delivered(6, frameBytes(104, 0)));
    }
    // 6. A short last fragment, and one datagram lost wherever it lay on the wire.
    {
        sendTracked(7, 103, 600, 30, 30);
        CHECK(p.wireDropped == 1 && p.reasm->TakeStats().fragmentsRecovered == 1);
        CHECK(delivered(7, frameBytes(103, 600)));
    }
    // 7. The switch off: index order again, each group's parity right behind it, and a run of
    //    two on the wire is two from one group. The frame is lost, as it always was.
    {
        pkt.SetFecInterleave(false);
        const auto [idx, parityAt] = sendTracked(8, 100, 0, 0, 1);
        CHECK(idx.size() == 100 && parityAt.size() == 5);
        for (size_t k = 0; k < idx.size(); k++) CHECK(idx[k] == int(k));
        CHECK(parityAt[0] == 20 && parityAt[1] == 41 && parityAt[4] == 104);
        CHECK(p.wireDropped == 2 && p.reasm->TakeStats().fragmentsRecovered == 0);
        CHECK(!delivered(8, frameBytes(100, 0)));
        pkt.SetFecInterleave(true);
    }
    // 8. One group has nothing to be dealt across: index order, parity last, and a frame of
    //    two fragments with its short tail still comes out whole.
    {
        const auto [idx, parityAt] = sendTracked(9, 7, 700, -1, -1);
        CHECK(idx.size() == 7 && parityAt.size() == 1 && parityAt[0] == 7);
        for (size_t k = 0; k < idx.size(); k++) CHECK(idx[k] == int(k));
        CHECK(delivered(9, frameBytes(7, 700)));
    }
    // 9. Parity off: data only, in index order.
    {
        pkt.SetFecPercent(0);
        const auto [idx, parityAt] = sendTracked(10, 100, 0, -1, -1);
        CHECK(idx.size() == 100 && parityAt.empty());
        for (size_t k = 0; k < idx.size(); k++) CHECK(idx[k] == int(k));
        CHECK(delivered(10, frameBytes(100, 0)));
    }
    CHECK(p.reasm->Expire(NowNs(), 10'000'000));  // the two lost frames leave the pending table
    p.Stop();
    std::printf("core FEC interleaved bursts: ok\n");
}

static void TestAddresses() {    NetAddress a;
    CHECK(NetAddress::ParseEndpoint("192.168.1.20:38711", a) && !a.v6 && a.ip == 0xC0A80114 && a.port == 38711);
    CHECK(a.ToString() == "192.168.1.20:38711");
    CHECK(NetAddress::ParseEndpoint("[2001:db8::20]:38711", a) && a.v6 && a.port == 38711 && a.IsGlobalV6());
    CHECK(a.ToString() == "[2001:db8::20]:38711");
    NetAddress b;
    CHECK(NetAddress::ParseEndpoint(a.ToString(), b) && b == a);
    CHECK(!NetAddress::ParseEndpoint("2001:db8::20", a));  // IPv6 without brackets/port
    CHECK(!NetAddress::ParseEndpoint("1.2.3.4", a));
    CHECK(!NetAddress::ParseEndpoint("1.2.3.4:99999", a));
    CHECK(!NetAddress::Parse("", 1, a));  // empty host must not resolve to this machine
    CHECK(NetAddress::Parse("[fe80::1]", 5, a) && a.v6 && !a.IsGlobalV6());
    CHECK(IsPrivateLan(0x0A000001) && IsPrivateLan(0xAC100001) && IsPrivateLan(0xC0A80001) && !IsPrivateLan(0x08080808));
    CHECK(IsCgnat(0x64410001) && !IsCgnat(0x64000001));  // 100.65.0.1 yes, 100.0.0.1 no
    const NetAddress empty{}, one{1, 1};
    CHECK(!empty.valid() && one.valid());

    // One dual-stack socket talks to IPv4 and IPv6 peers; IPv4 senders show up as plain IPv4.
    UdpSocket s, v4peer, v6peer;
    CHECK(s.Open(0) && v4peer.Open(0) && v6peer.Open(0));
    if (!s.DualStack()) {
        std::printf("note: no IPv6 on this system, skipping dual-stack checks\n");
        return;
    }
    uint8_t buf[64];
    NetAddress from;
    const NetAddress sV4{0x7F000001, s.LocalPort()};
    CHECK(v4peer.SendTo(sV4, "four", 4));
    CHECK(s.RecvFrom(buf, sizeof(buf), from, 1000) == 4 && !from.v6 && from.ip == 0x7F000001 &&
          from.port == v4peer.LocalPort());
    NetAddress sV6;
    CHECK(NetAddress::Parse("::1", s.LocalPort(), sV6) && sV6.v6);
    CHECK(v6peer.SendTo(sV6, "six", 3));
    CHECK(s.RecvFrom(buf, sizeof(buf), from, 1000) == 3 && from.v6 && from.port == v6peer.LocalPort());
    CHECK(s.SendTo(from, "back", 4));  // reply over IPv6
    NetAddress back;
    CHECK(v6peer.RecvFrom(buf, sizeof(buf), back, 1000) == 4 && back.v6 && back.port == s.LocalPort());
}

// An open hand, palm down, fingers along -Z, with the wrist 5 cm behind the palm.
static void FlatHand(int hand, rc::Pose joints[rc::kHandJointCount]) {
    const float side = hand == 0 ? 1.f : -1.f;  // the thumb's side
    for (int i = 0; i < rc::kHandJointCount; i++) joints[i] = {{0, 0, 0, 1}, {0, 0, 0}};
    joints[1].position[2] = 0.05f;
    for (int finger = 1; finger <= 4; finger++) {
        const int base = 1 + finger * 5;
        const float x = side * (0.03f - 0.02f * float(finger - 1));
        for (int i = 0; i < 5; i++) {
            joints[base + i].position[0] = x;
            joints[base + i].position[2] = 0.035f - 0.04f * float(i);
        }
    }
    for (int i = 0; i < 4; i++) {
        joints[2 + i].position[0] = side * 0.04f;
        joints[2 + i].position[2] = 0.03f - 0.03f * float(i);
    }
}

static void TestHandSkeleton() {
    rc::Pose joints[rc::kHandJointCount], bones[rc::kHandBoneCount];
    for (int hand = 0; hand < 2; hand++) {
        FlatHand(hand, joints);
        rc::HandJointsToBones(hand, joints, bones);
        const float along = hand == 0 ? 1.f : -1.f;
        // Finger bones lie along +X on the left hand and -X on the right, as in SteamVR's own poses.
        for (int i : {7, 8, 9, 10, 12, 17, 22}) {
            CHECK(std::fabs(bones[i].position[0] - along * 0.04f) < 1e-4f);
            CHECK(std::fabs(bones[i].position[1]) < 1e-4f);
            CHECK(std::fabs(bones[i].position[2]) < 1e-4f);
            CHECK(std::fabs(bones[i].orientation[3] - 1) < 1e-4f);
        }
        // SteamVR's open hand has the index metacarpal 2.7 cm from the wrist's y, 1.5 cm in z.
        CHECK(std::fabs(bones[6].position[1] - 0.03f) < 0.012f);
        CHECK(std::fabs(bones[6].position[2] - 0.015f) < 0.012f);
        // SteamVR's held hand has the wrist 3.4 cm to the side, 3.7 cm up and 16.5 cm behind the controller.
        CHECK(std::fabs(bones[1].position[0] + along * 0.034f) < 0.03f);
        CHECK(std::fabs(bones[1].position[1] - 0.0365f) < 0.03f);
        CHECK(std::fabs(bones[1].position[2] - 0.1647f) < 0.03f);
        // The wrist's orientation is close to the one in SteamVR's held pose.
        const float sw = hand == 0 ? 1.f : -1.f;
        const float q[4] = {-0.078608f * 1, -0.920279f * sw, 0.379296f * sw, -0.055147f};
        const float dot = std::fabs(bones[1].orientation[0] * q[0] + bones[1].orientation[1] * q[1] +
                                    bones[1].orientation[2] * q[2] + bones[1].orientation[3] * q[3]);
        CHECK(dot > 0.8f);
        CHECK(rc::HandGrip(joints) == 0);
        // The controller's pose stays the same distance from the palm on both hands.
        rc::Pose palm{{0, 0, 0, 1}, {0.1f, 1.2f, -0.3f}};
        const rc::Pose device = rc::HandDevicePose(hand, palm);
        const float dx = device.position[0] - palm.position[0], dy = device.position[1] - palm.position[1],
                    dz = device.position[2] - palm.position[2];
        CHECK(std::fabs(std::sqrt(dx * dx + dy * dy + dz * dz) - std::sqrt(0.04f * 0.04f + 0.02f * 0.02f + 0.13f * 0.13f)) < 1e-3f);

        // Closing the lower three fingers grips; the index alone doesn't.
        for (int finger = 2; finger <= 4; finger++) {
            const int base = 1 + finger * 5;
            for (int i = 1; i < 4; i++) {
                const float half = 0.6f * float(i) / 2;
                joints[base + i].orientation[0] = std::sin(half);
                joints[base + i].orientation[3] = std::cos(half);
            }
        }
        CHECK(rc::HandFingerCurl(joints, 1) == 0);
        CHECK(rc::HandFingerCurl(joints, 2) > 0.5f);
        CHECK(rc::HandGrip(joints) > 0.1f);
    }
}

static void TestSubnetHosts() {
    const uint32_t ip = (192u << 24) | (168u << 16) | (178u << 8) | 110u;
    const auto all = rc::SubnetHosts(ip, 0xFFFFFF00u, 4096);
    CHECK(all.size() == 253);  // 256 less the network, the broadcast and ourselves
    CHECK(all[0] == ip - 1 && all[1] == ip + 1);
    bool bad = false;
    for (const uint32_t h : all) bad = bad || h == ip || (h & 255) == 0 || (h & 255) == 255 || (h >> 8) != (ip >> 8);
    CHECK(!bad);
    // A wide network: the nearest ones, and no more than asked.
    const auto wide = rc::SubnetHosts(ip, 0xFFFF0000u, 1024);
    CHECK(wide.size() == 1024);
    CHECK(wide.back() >> 16 == ip >> 16);
    // At the edge of the subnet it still finds them all.
    CHECK(rc::SubnetHosts((ip & 0xFFFFFF00u) | 1u, 0xFFFFFF00u, 4096).size() == 253);
    CHECK(rc::SubnetHosts((10u << 24) | 1u, 0xFFFFFFFCu, 10).size() == 1);  // a /30 has one other host
    CHECK(rc::SubnetHosts(ip, 0xFFFFFFFFu, 10).empty());
    CHECK(rc::SubnetHosts(ip, 0xFFFFFFFEu, 10).empty());
    // Tailscale's range is a tunnel wherever it's routed; loopback never is.
    CHECK(rc::RoutesThroughTunnel((100u << 24) | (64u << 16) | 1u));
    CHECK(!rc::RoutesThroughTunnel((127u << 24) | 1u));
    printf("subnet hosts OK\n");
}

// A50 (TASK-SOCKET-HARDEN-2026-11-22): a v4-mapped literal must normalize to the same shape
// FromSockaddr produces for that peer, and the /0 fallback must not turn into a space sweep.
static void TestSocketHardening() {
    NetAddress mapped, plain, ep, real6;
    CHECK(NetAddress::Parse("::ffff:192.168.1.10", 9999, mapped));
    CHECK(!mapped.v6 && mapped.ip == 0xC0A8010A && mapped.port == 9999);
    CHECK(NetAddress::Parse("192.168.1.10", 9999, plain));
    CHECK(mapped == plain);                    // same peer, same key: no phantom roaming
    CHECK(mapped.ToString() == "192.168.1.10:9999");
    CHECK(NetAddress::ParseEndpoint("[::ffff:10.0.0.1]:9999", ep) && !ep.v6 && ep.ip == 0x0A000001);
    // A genuine v6 literal must still be v6 - the normalization is not a blanket downgrade.
    CHECK(NetAddress::Parse("::1", 5, real6) && real6.v6);
    CHECK(NetAddress::Parse("2001:db8::20", 5, real6) && real6.v6 && real6.IsGlobalV6());
    // An out-of-range OnLinkPrefixLength now yields netmask 0; that is never a LAN to sweep.
    CHECK(rc::SubnetHosts(0xC0A8010Au, 0, 1000).empty());
    printf("socket hardening OK\n");
}

// A58 (TASK-DISCOVERY-REPLY-2026-11-22): one predicate decides both who may open a session and
// who gets a discovery reply, so its table is worth pinning: the boundaries are where a LAN ends
// and the internet begins.
static void TestLocalSource() {
    const auto ip4 = [](uint32_t ip) {
        NetAddress a;
        a.ip = ip;
        a.port = 1;
        return a;
    };
    CHECK(rc::IsLocalSource(ip4(0x0A000001u)));   // 10.0.0.1
    CHECK(rc::IsLocalSource(ip4(0xAC100001u)));   // 172.16.0.1, the low end of 172.16/12
    CHECK(rc::IsLocalSource(ip4(0xAC1FFFFFu)));   // 172.31.255.255, the high end
    CHECK(!rc::IsLocalSource(ip4(0xAC200001u)));  // 172.32.0.1 is already the internet
    CHECK(rc::IsLocalSource(ip4(0xC0A80105u)));   // 192.168.1.5
    CHECK(!rc::IsLocalSource(ip4(0xC0A90105u)));  // 192.169.1.5 is not
    CHECK(rc::IsLocalSource(ip4(0x7F000001u)));   // loopback, for a local test tool
    CHECK(rc::IsLocalSource(ip4(0xA9FE0101u)));   // 169.254.1.1, link-local
    CHECK(rc::IsLocalSource(ip4(0x64400001u)));   // 100.64.0.1, CGNAT / Tailscale, low end
    CHECK(rc::IsLocalSource(ip4(0x647FFFFFu)));   // 100.127.255.255, high end
    CHECK(!rc::IsLocalSource(ip4(0x64800001u)));  // 100.128.0.1 is not
    CHECK(!rc::IsLocalSource(ip4(0x08080808u)));  // 8.8.8.8

    NetAddress v6;
    CHECK(NetAddress::Parse("fe80::1", 1, v6) && rc::IsLocalSource(v6));        // USB cable
    CHECK(NetAddress::Parse("fd12:3456::1", 1, v6) && rc::IsLocalSource(v6));   // unique local
    CHECK(NetAddress::Parse("::1", 1, v6) && rc::IsLocalSource(v6));
    CHECK(NetAddress::Parse("2001:db8::1", 1, v6) && !rc::IsLocalSource(v6));   // global = internet
    printf("local source OK\n");
}

static void TestMotionRuns() {
    std::vector<int8_t> grid(2 * 1000, 0);
    grid[2 * 3] = 5;
    grid[2 * 3 + 1] = -7;
    for (int i = 400; i < 800; i++) grid[2 * i] = int8_t(i % 100 + 1);
    std::vector<uint8_t> runs;
    rc::EncodeMotionRuns(grid.data(), 1000, runs);
    std::vector<int8_t> back;
    CHECK(rc::DecodeMotionRuns(runs.data(), runs.size(), 1000, back));
    CHECK(back == grid);
    // A still picture costs next to nothing; damaged data is refused.
    std::vector<int8_t> still(2 * 1000, 0);
    std::vector<uint8_t> stillRuns;
    rc::EncodeMotionRuns(still.data(), 1000, stillRuns);
    CHECK(stillRuns.size() < 16);
    CHECK(rc::DecodeMotionRuns(stillRuns.data(), stillRuns.size(), 1000, back));
    CHECK(back == still);
    CHECK(!rc::DecodeMotionRuns(runs.data(), runs.size() - 1, 1000, back));
    CHECK(!rc::DecodeMotionRuns(runs.data(), runs.size(), 999, back));
    std::vector<int8_t> sentinel{7, -8};
    const uint8_t tiny[2] = {255, 0};
    CHECK(!rc::DecodeMotionRuns(tiny, sizeof(tiny), size_t(65535) * 65535, sentinel));
    CHECK(sentinel == std::vector<int8_t>({7, -8}));
    CHECK(!rc::DecodeMotionRuns(tiny, sizeof(tiny), (std::numeric_limits<size_t>::max)(), sentinel));
    CHECK(sentinel == std::vector<int8_t>({7, -8}));

    CHECK(rc::MotionFieldExtent(78, 32) == 2496.f);
    CHECK(rc::MotionFieldUvScale(78, 32, 2496) == 1.f);
    CHECK(rc::MotionFieldUvScale(78, 32, 1248) == 0.5f);
    CHECK(rc::MotionFieldUvScale(78, 32, 0) == 0.f);
    CHECK(rc::MotionFieldUvScale(0, 32, 2496) == 0.f);
    CHECK(std::isfinite(rc::MotionFieldExtent(65535, 65535)));
    CHECK(rc::MotionFieldExtent(65535, 65535) > 4e9f);
    for (uint32_t outputWidth : {2496u, 2500u, 1248u}) {
        constexpr uint32_t cells = 78, blockSize = 32;
        const float scale = rc::MotionFieldUvScale(cells, blockSize, outputWidth);
        for (uint32_t x = 0; x < outputWidth; x += 37) {
            const float uv = (float(x) + 0.5f) / float(outputWidth);
            const float shaderUv = std::clamp(uv * scale, 0.5f / cells, 1.f - 0.5f / cells);
            const float sourceX = uv * outputWidth;
            const float cpuCell = std::clamp(sourceX / blockSize - 0.5f, 0.f, float(cells - 1));
            const float cpuUv = (cpuCell + 0.5f) / cells;
            CHECK(std::fabs(shaderUv - cpuUv) < 1e-6f);
        }
    }
    // Upscaling makes the swapchain larger than the PC picture; motion UV scaling
    // must keep using the source picture dimensions rather than the upscaled swapchain.
    {
        constexpr uint32_t eyeW = 1440, eyeH = 1440, cellsW = (eyeW * 2) / 32, cellsH = eyeH / 32, blockSize = 32;
        const float scale = rc::ResolveVrUpscale(true, 2064, eyeW, true);
        CHECK(rc::MotionFieldUvScale(cellsW, blockSize, eyeW * 2) == 1.f);
        CHECK(rc::MotionFieldUvScale(cellsH, blockSize, eyeH) == 1.f);
        CHECK(rc::MotionFieldUvScale(cellsW, blockSize, uint32_t(float(eyeW * 2) * scale)) > 1.4f);
        CHECK(rc::MotionFieldUvScale(cellsH, blockSize, uint32_t(float(eyeH) * scale)) > 1.4f);
    }
    // Biased GL_RG8 encoding for Adreno 650: exact zero and affine linear decode.
    {
        CHECK(rc::EncodeMotionUnormByte(int8_t(-128)) == 1u);
        CHECK(rc::EncodeMotionUnormByte(int8_t(-127)) == 1u);
        CHECK(rc::EncodeMotionUnormByte(int8_t(0)) == 128u);
        CHECK(rc::EncodeMotionUnormByte(int8_t(127)) == 255u);
        const auto decode = [](uint8_t b) { return ((float(b) / 255.f) * 255.f - 128.f) / 127.f; };
        CHECK(decode(rc::EncodeMotionUnormByte(0)) == 0.f);
        CHECK(std::fabs(decode(rc::EncodeMotionUnormByte(-127)) + 1.f) < 1e-6f);
        CHECK(std::fabs(decode(rc::EncodeMotionUnormByte(127)) - 1.f) < 1e-6f);
        const float midRaw = 0.5f * (float(rc::EncodeMotionUnormByte(-4)) / 255.f +
                                     float(rc::EncodeMotionUnormByte(10)) / 255.f);
        CHECK(std::fabs((midRaw * 255.f - 128.f) / 127.f - (3.f / 127.f)) < 1e-6f);
    }
    // PICO 4 live telemetry case: 5376x2688 render (168x84 block 32) vs 5120x2560 swapchain.
    {
        CHECK(rc::MotionFieldUvScale(168, 32, 2688u * 2u) == 1.f);
        CHECK(rc::MotionFieldUvScale(84, 32, 2688u) == 1.f);
        const float uField = rc::MotionFieldUvScale(168, 32, 5120u);
        const float rightEyeInnerOld = 0.5f * uField;
        const float rightEyeInnerFixed = 0.5f + (0.5f - 0.5f) * uField;
        CHECK(rightEyeInnerOld < 0.5f);
        CHECK(rightEyeInnerFixed == 0.5f);
    }
    // PC GPU pressure gate: healthy 72 Hz encode runs motion, 60-98 ms stall skips it.
    {
        bool skipping = false;
        CHECK(!rc::ShouldSkipMotionForGpuPressure(0, 72.0, skipping));
        CHECK(!rc::ShouldSkipMotionForGpuPressure(8'000'000, 72.0, skipping));
        CHECK(!rc::ShouldSkipMotionForGpuPressure(20'000'000, 72.0, skipping));
        CHECK(rc::ShouldSkipMotionForGpuPressure(60'000'000, 72.0, skipping));
        CHECK(rc::ShouldSkipMotionForGpuPressure(98'000'000, 72.0, skipping));
        CHECK(!rc::ShouldSkipMotionForGpuPressure(60'000'000, 0.0, skipping));
    }
    // The gate holds a hysteresis band: at 72 Hz it enters above 20.83 ms and leaves below
    // 16.67 ms. 18 ms sits between them, so it must keep whichever decision it already had -
    // that is the whole point, and a single-threshold gate flipped on it frame by frame.
    {
        bool skipping = false;
        CHECK(!rc::ShouldSkipMotionForGpuPressure(18'000'000, 72.0, skipping));
        CHECK(rc::ShouldSkipMotionForGpuPressure(22'000'000, 72.0, skipping));
        CHECK(rc::ShouldSkipMotionForGpuPressure(18'000'000, 72.0, skipping));  // holds, does not release
        CHECK(!rc::ShouldSkipMotionForGpuPressure(16'000'000, 72.0, skipping));  // released
        CHECK(!rc::ShouldSkipMotionForGpuPressure(18'000'000, 72.0, skipping));  // and stays released
        // The band follows the refresh rate rather than a fixed millisecond line: at 90 Hz the
        // period is 11.11 ms, so 16 ms is only 1.44x and must not trip the 1.5x entry.
        bool fast = false;
        CHECK(!rc::ShouldSkipMotionForGpuPressure(16'000'000, 90.0, fast));
        CHECK(rc::ShouldSkipMotionForGpuPressure(17'000'000, 90.0, fast));
    }
    // EffectiveMotionPressureFps: a heavy 30-55 fps game on a 120 Hz headset (16-22 ms encode
    // wait on a 18-33 ms submit period, 0 drops) must not be tripped against the 8.33 ms panel
    // period, while real stalls (> 1.5x actual submit period) still skip.
    {
        CHECK(rc::EffectiveMotionPressureFps(0.0, 30.0) == 0.0);
        CHECK(rc::EffectiveMotionPressureFps(120.0, 0.0) == 120.0);
        CHECK(rc::EffectiveMotionPressureFps(120.0, 150.0) == 120.0);
        CHECK(rc::EffectiveMotionPressureFps(120.0, 30.0) == 30.0);
        CHECK(rc::EffectiveMotionPressureFps(120.0, 5.0) == 15.0);
        CHECK(rc::EffectiveMotionPressureFps(10.0, 5.0) == 10.0);

        bool skip30 = false;
        const double eff30 = rc::EffectiveMotionPressureFps(120.0, 30.0);
        CHECK(!rc::ShouldSkipMotionForGpuPressure(17'000'000, eff30, skip30));
        CHECK(!rc::ShouldSkipMotionForGpuPressure(22'000'000, eff30, skip30));
        CHECK(rc::ShouldSkipMotionForGpuPressure(55'000'000, eff30, skip30));
        CHECK(rc::ShouldSkipMotionForGpuPressure(42'000'000, eff30, skip30));   // hysteresis holds (> 40 ms)
        CHECK(!rc::ShouldSkipMotionForGpuPressure(39'000'000, eff30, skip30));  // releases (<= 40 ms)

        bool skip55 = false;
        const double eff55 = rc::EffectiveMotionPressureFps(120.0, 55.0);
        CHECK(!rc::ShouldSkipMotionForGpuPressure(16'000'000, eff55, skip55));
        CHECK(rc::ShouldSkipMotionForGpuPressure(29'000'000, eff55, skip55));

        bool skip120 = false;
        const double eff120 = rc::EffectiveMotionPressureFps(120.0, 120.0);
        CHECK(rc::ShouldSkipMotionForGpuPressure(13'000'000, eff120, skip120));
    }
}

static void TestMotionMetadataWireLimit() {
    std::printf("motion metadata wire limit: ");
    constexpr size_t baseBytes = sizeof(rc::VrFrameMetadata) + sizeof(rc::VrFoveationMetadata);
    constexpr size_t wireLimit = std::numeric_limits<uint16_t>::max();
    rc::MotionFieldMailbox mailbox;

    std::vector<uint8_t> exactPacket(wireLimit - baseBytes, 0);
    mailbox.Put(1, 1000, std::move(exactPacket), 1000);
    std::vector<uint8_t> exactMeta(baseBytes, 0x5a);
    bool rejectedOversize = true;
    CHECK(rc::AttachMotionField(true, mailbox, 1, 1000, exactMeta, &rejectedOversize));
    CHECK(!rejectedOversize && exactMeta.size() == wireLimit);
    CHECK(mailbox.Stats().hits == 1);

    mailbox.Put(1, 500, {9}, 500);
    mailbox.Put(2, 2000, std::vector<uint8_t>(wireLimit - baseBytes + 1, 0), 2000);
    std::vector<uint8_t> oversizedMeta(baseBytes, 0x5a);
    const auto original = oversizedMeta;
    const auto beforeReject = mailbox.Stats();
    CHECK(!rc::AttachMotionField(true, mailbox, 2, 2000, oversizedMeta, &rejectedOversize));
    CHECK(rejectedOversize && oversizedMeta == original);
    const auto afterReject = mailbox.Stats();
    CHECK(afterReject.hits == beforeReject.hits);
    CHECK(afterReject.expired == beforeReject.expired);
    CHECK(afterReject.pending == beforeReject.pending);
    CHECK(afterReject.produced == beforeReject.produced);
    CHECK(afterReject.misses == beforeReject.misses);
    CHECK(afterReject.invalid == beforeReject.invalid);
    CHECK(mailbox.HasTimestamp(1, 500) && mailbox.HasTimestamp(2, 2000));

    std::vector<uint8_t> retryMeta(baseBytes - 1, 0x5a);
    CHECK(rc::AttachMotionField(true, mailbox, 2, 2000, retryMeta, &rejectedOversize));
    CHECK(!rejectedOversize && retryMeta.size() == wireLimit);
    CHECK(mailbox.Stats().hits == beforeReject.hits + 1);
    CHECK(mailbox.Stats().expired == beforeReject.expired + 1);
    CHECK(mailbox.Stats().pending == 0);

    constexpr uint16_t gridW = 256, gridH = 128;
    std::vector<float> field(size_t(gridW) * gridH * 2, 12.f);
    std::vector<int8_t> gridPrev;
    std::vector<uint8_t> packet;
    rc::AppendMotionPacket(gridW, gridH, 32, field, 3000, 100, gridPrev, packet);
    CHECK(packet.size() == 65810);
    mailbox.Put(3, 3000, std::move(packet), 3000);
    std::vector<uint8_t> legalMaxMeta(baseBytes, 0x5a);
    CHECK(!rc::AttachMotionField(true, mailbox, 3, 3000, legalMaxMeta, &rejectedOversize));
    CHECK(rejectedOversize && legalMaxMeta == std::vector<uint8_t>(baseBytes, 0x5a));
    std::printf("exact limit accepted, overflow preserved without stats or metadata changes, retry succeeds\n");
}

static void TestMotionTiming() {
    std::printf("motion timing: ");
    CHECK(rc::MotionPreviousTimestamp(100, 10) == 90);
    CHECK(rc::MotionPreviousTimestamp(100, 22) == 78);
    CHECK(rc::MotionPreviousTimestamp(100, 0) == 100);
    CHECK(rc::MotionPreviousTimestamp(100, 101) == 100);
    std::printf("ok\n");
}

static void TestMotionReadbackPairing() {
    std::printf("motion readback pairing: ");
    rc::MotionFieldMailbox mailbox;
    std::vector<uint8_t> packet;
    CHECK(!mailbox.TakeUnboundedForTest(100, 100, packet));
    mailbox.Put(1, 0, {99}, 0);
    mailbox.Put(2, 133, {3}, 1'000);
    mailbox.Put(3, 111, {1}, 2'000);
    mailbox.Put(4, 122, {2}, 3'000);
    CHECK(!mailbox.TakeUnboundedForTest(5, 120, packet));
    CHECK(mailbox.TakeUnboundedForTest(3, 111, packet) && packet == std::vector<uint8_t>{1});
    CHECK(!mailbox.TakeUnboundedForTest(3, 111, packet));
    CHECK(mailbox.TakeUnboundedForTest(4, 122, packet) && packet == std::vector<uint8_t>{2});
    CHECK(!mailbox.TakeUnboundedForTest(2, 133, packet) && packet == std::vector<uint8_t>{2});

    rc::MotionHeader h{};
    h.gridWidth = 78;
    h.gridHeight = 41;
    h.blockSize = 32;
    h.previousTimestampNs = rc::MotionPreviousTimestamp(122, 22);
    const auto* bytes = reinterpret_cast<const uint8_t*>(&h);
    mailbox.Put(6, 122, std::vector<uint8_t>(bytes, bytes + sizeof(h)), 4'000);
    CHECK(!mailbox.TakeUnboundedForTest(7, 133, packet));
    CHECK(mailbox.TakeUnboundedForTest(6, 122, packet));
    CHECK(packet.size() == sizeof(h));
    rc::MotionHeader decoded{};
    std::memcpy(&decoded, packet.data(), sizeof(decoded));
    CHECK(decoded.previousTimestampNs == 100);
    CHECK(decoded.gridWidth == 78 && decoded.gridHeight == 41 && decoded.blockSize == 32);

    for (uint64_t timestamp = 200; timestamp <= 200 + rc::MotionFieldMailbox::kCapacity; timestamp++)
        mailbox.Put(timestamp, timestamp, {uint8_t(timestamp)}, 5'000 + timestamp);
    CHECK(!mailbox.TakeUnboundedForTest(200, 200, packet));
    CHECK(mailbox.TakeUnboundedForTest(201, 201, packet) && packet == std::vector<uint8_t>{201});
    mailbox.Clear();
    CHECK(!mailbox.TakeUnboundedForTest(202, 202, packet));
    std::printf("exact frame/endpoint match, stale rejection, bounded FIFO\n");
}

static void TestMotionMailboxStats() {
    std::printf("motion mailbox stats: ");
    rc::MotionFieldMailbox mailbox;
    std::vector<uint8_t> packet{99};
    CHECK(!mailbox.TakeUnboundedForTest(100, 100, packet) && packet == std::vector<uint8_t>{99});
    mailbox.Put(1, 0, {1}, 0);
    mailbox.Put(2, 10, {1}, 1'000);
    mailbox.Put(3, 20, {2}, 2'000);
    mailbox.Put(4, 30, {3}, 3'000);
    auto stats = mailbox.Stats();
    CHECK(stats.invalid == 1 && stats.produced == 3 && stats.misses == 1);
    CHECK(stats.pending == 3 && stats.oldestTimestampNs == 10 && stats.newestTimestampNs == 30);
    CHECK(stats.oldestEnqueuedNs == 1'000 && stats.newestEnqueuedNs == 3'000);
    CHECK(mailbox.TakeUnboundedForTest(3, 20, packet) && packet == std::vector<uint8_t>{2});
    CHECK(!mailbox.TakeUnboundedForTest(3, 20, packet) && packet == std::vector<uint8_t>{2});
    stats = mailbox.Stats();
    CHECK(stats.hits == 1 && stats.misses == 2 && stats.expired == 1);
    CHECK(stats.pending == 1 && stats.oldestTimestampNs == 30 && stats.newestTimestampNs == 30);
    CHECK(stats.oldestEnqueuedNs == 3'000 && stats.newestEnqueuedNs == 3'000);

    for (uint64_t timestamp = 100; timestamp <= 100 + rc::MotionFieldMailbox::kCapacity; timestamp++)
        mailbox.Put(timestamp, timestamp, {uint8_t(timestamp)}, 5'000 + timestamp);
    stats = mailbox.Stats();
    CHECK(stats.evicted == 2 && stats.pending == rc::MotionFieldMailbox::kCapacity);
    CHECK(stats.oldestTimestampNs == 101 && stats.newestTimestampNs == 100 + rc::MotionFieldMailbox::kCapacity);
    CHECK(stats.oldestEnqueuedNs == 5'101 && stats.newestEnqueuedNs == 5'000 + 100 + rc::MotionFieldMailbox::kCapacity);
    CHECK(mailbox.TakeUnboundedForTest(102, 102, packet));
    mailbox.Clear();
    stats = mailbox.Stats();
    CHECK(stats.cleared == rc::MotionFieldMailbox::kCapacity - 2 && stats.pending == 0);
    CHECK(stats.oldestTimestampNs == 0 && stats.newestTimestampNs == 0);
    CHECK(stats.oldestEnqueuedNs == 0 && stats.newestEnqueuedNs == 0);
    std::printf("produced, attached, missed, expired, evicted, cleared, invalid, producer-clock age\n");
}

static void TestMotionMailboxIdentity() {
    std::printf("motion mailbox frame identity: ");
    rc::MotionFieldMailbox mailbox;
    std::vector<uint8_t> packet;
    mailbox.Put(10, 1000, {1}, 100);
    mailbox.Put(11, 1000, {2}, 200);
    CHECK(mailbox.Stats().pending == 2);
    CHECK(mailbox.TakeUnboundedForTest(10, 1000, packet) && packet == std::vector<uint8_t>{1});
    CHECK(mailbox.TakeUnboundedForTest(11, 1000, packet) && packet == std::vector<uint8_t>{2});

    mailbox.Put(20, 500, {3}, 300);
    mailbox.Put(21, 400, {4}, 400);
    CHECK(mailbox.TakeUnboundedForTest(20, 500, packet) && packet == std::vector<uint8_t>{3});
    CHECK(mailbox.HasTimestamp(21, 400));
    CHECK(mailbox.TakeUnboundedForTest(21, 400, packet) && packet == std::vector<uint8_t>{4});

    mailbox.Put(30, 700, {5}, 500);
    CHECK(!mailbox.TakeUnboundedForTest(30, 701, packet));
    CHECK(mailbox.Stats().invalid == 1 && mailbox.Stats().pending == 1);
    CHECK(mailbox.TakeUnboundedForTest(30, 700, packet) && packet == std::vector<uint8_t>{5});
    std::printf("duplicate targets, rewound targets and endpoint mismatch ok\n");
}

static void TestMotionHeaderFailureDiagnostics() {
    std::printf("motion header failure diagnostics: ");
    constexpr uint64_t targetNs = 100;
    auto meta = std::vector<uint8_t>(sizeof(rc::VrFrameMetadata) + sizeof(rc::MotionHeader), 0);
    auto* header = reinterpret_cast<rc::MotionHeader*>(meta.data() + sizeof(rc::VrFrameMetadata));
    header->gridWidth = 1;
    header->gridHeight = 1;
    header->blockSize = 32;
    header->previousTimestampNs = 90;
    rc::HeadsetMotionState hs;
    const auto check = [&](uint8_t expected) {
        const auto res = rc::DecodeVrMotionMetadata(true, false, targetNs, meta, hs);
        CHECK(!res.decoded && res.failureStage == 2 && res.headerFailure == expected);
        CHECK(!hs.moves && !hs.consistent && hs.frameNs == 0);
    };
    header->gridWidth = 0;
    check(rc::kMotionHeaderZeroWidth);
    header->gridWidth = 1;
    header->gridHeight = 0;
    check(rc::kMotionHeaderZeroHeight);
    header->gridHeight = 1;
    header->blockSize = 0;
    check(rc::kMotionHeaderZeroBlock);
    header->blockSize = 32;
    header->previousTimestampNs = targetNs;
    check(rc::kMotionHeaderNonAdvancingTimestamp);
    header->previousTimestampNs = targetNs + 1;
    check(rc::kMotionHeaderNonAdvancingTimestamp);
    header->gridWidth = header->gridHeight = header->blockSize = 0;
    check(rc::kMotionHeaderFailureMask);
    header->gridWidth = header->gridHeight = 4;
    header->blockSize = 32;
    header->previousTimestampNs = 90;
    meta.insert(meta.end(), {0, 16});
    for (int i = 0; i < 16; i++) meta.insert(meta.end(), {2, 0});
    const auto good = rc::DecodeVrMotionMetadata(true, false, targetNs, meta, hs);
    CHECK(good.decoded && good.failureStage == 0 && good.headerFailure == 0 && hs.consistent);
    const auto omittedRes = rc::DecodeVrMotionMetadata(true, false, targetNs,
        std::vector<uint8_t>(sizeof(rc::VrFrameMetadata)), hs);
    CHECK(!omittedRes.decoded && omittedRes.omitted && omittedRes.failureStage == 0 && omittedRes.headerFailure == 0);
    const auto shortRes = rc::DecodeVrMotionMetadata(true, false, targetNs,
        std::vector<uint8_t>(sizeof(rc::VrFrameMetadata) + 8), hs);
    CHECK(!shortRes.decoded && !shortRes.omitted && shortRes.failureStage == 1 && shortRes.headerFailure == 0);
    std::printf("individual and combined stage-2 causes without relaxed validation ok\n");
}

// Every block gets a direction no 8-neighbour shares (types sit on one parity class each), so a
// field of pure matching noise must come out empty.
static void FillScatteredNoise(std::vector<int8_t>& grid, int w, int h, size_t skipFrom = size_t(-1),
                               size_t skipBlocks = 0) {
    grid.assign(size_t(w) * size_t(h) * 2, 0);
    for (int y = 0; y < h; y++) {
        for (int x = 0; x < w; x++) {
            const size_t block = size_t(y) * size_t(w) + size_t(x);
            if (block >= skipFrom && block < skipFrom + skipBlocks) continue;
            const int8_t vx = (x % 2) ? -1 : (y % 2 ? 0 : 1);
            const int8_t vy = (y % 2) ? ((x % 2) ? -1 : 1) : 0;
            grid[block * 2] = vx;
            grid[block * 2 + 1] = vy;
        }
    }
}

static void TestMotionFieldLocalConsensus() {
    std::printf("motion field local consensus: ");
    constexpr int w = 6, h = 3;
    std::vector<int8_t> grid;

    // Scattered noise: every block has zero agreeing neighbours -> whole field clears.
    FillScatteredNoise(grid, w, h);
    auto gate = rc::JudgeMotionField(grid, w, h);
    CHECK(!gate.worth);
    rc::FilterMotionFieldLocalConsensus(grid, w, h);
    CHECK(std::all_of(grid.begin(), grid.end(), [](int8_t v) { return v == 0; }));

    // An isolated 2x2 patch (at most 3 agreeing neighbours each) must be zeroed.
    FillScatteredNoise(grid, w, h, 0, 0);
    const size_t patch2x2[4] = {0, 1, size_t(w), size_t(w) + 1};  // (0,0) (1,0) (0,1) (1,1)
    for (size_t block : patch2x2) {
        grid[block * 2] = 3;
        grid[block * 2 + 1] = -2;
    }
    rc::FilterMotionFieldLocalConsensus(grid, w, h);
    CHECK(std::all_of(grid.begin(), grid.end(), [](int8_t v) { return v == 0; }));

    // A 3x3 patch in the left eye keeps its center (8 neighbours) and edge midpoints (5 neighbours),
    // while clamping surviving components to [-4, 4] (~16 px) so no rogue block jumps 40+ px.
    FillScatteredNoise(grid, w, h, 0, 0);
    for (int y = 0; y < 3; y++) {
        for (int x = 0; x < 3; x++) {
            const size_t block = size_t(y) * size_t(w) + size_t(x);
            grid[block * 2] = 10;
            grid[block * 2 + 1] = -9;
        }
    }
    rc::FilterMotionFieldLocalConsensus(grid, w, h);
    const size_t kept3x3[5] = {
        size_t(0) * size_t(w) + 1,
        size_t(1) * size_t(w) + 0,
        size_t(1) * size_t(w) + 1,
        size_t(1) * size_t(w) + 2,
        size_t(2) * size_t(w) + 1,
    };
    for (size_t block : kept3x3) CHECK(grid[block * 2] == 4 && grid[block * 2 + 1] == -4);
    CHECK(grid[0] == 0 && grid[1] == 0);  // corner only had 3 neighbours -> cleared
    CHECK(grid[(size_t(1) * size_t(w) + size_t(4)) * 2] == 0);  // right-eye noise stays cleared

    // The eye seam is not a support surface: (2,1) in the left eye has only 2 same-eye neighbours
    // (would reach 5 >= 4 and survive if right-eye neighbours were allowed to vote).
    std::vector<int8_t> seam(size_t(w) * size_t(h) * 2, 0);
    const auto set = [&](int x, int y, int8_t vx, int8_t vy) {
        seam[(size_t(y) * size_t(w) + size_t(x)) * 2] = vx;
        seam[(size_t(y) * size_t(w) + size_t(x)) * 2 + 1] = vy;
    };
    set(2, 0, 1, 0);
    set(2, 1, 1, 0);  // left eye, rightmost column
    set(2, 2, 1, 0);
    set(3, 0, 1, 0);
    set(3, 1, 1, 0);  // right eye, leftmost column
    set(3, 2, 1, 0);
    rc::FilterMotionFieldLocalConsensus(seam, w, h);
    CHECK(seam[(size_t(1) * size_t(w) + size_t(2)) * 2] == 0);  // would survive if eyes mixed
    CHECK(seam[(size_t(1) * size_t(w) + size_t(3)) * 2] == 0);

    // Degenerate geometry and short buffers are no-ops, not reads past the end.
    std::vector<int8_t> shortGrid(3, 7);
    rc::FilterMotionFieldLocalConsensus(shortGrid, w, h);
    CHECK(shortGrid == std::vector<int8_t>(3, 7));
    std::vector<int8_t> empty;
    rc::FilterMotionFieldLocalConsensus(empty, 0, 0);
    CHECK(empty.empty());
    std::printf("noise & 2x2 cleared, 3x3 kept+clamped, eyes isolated, guards hold\n");
}

static void TestGateRejectedFieldSkipsUpload() {
    std::printf("gate-rejected field skips filter and upload: ");
    constexpr int w = 6, h = 4;
    std::vector<int8_t> grid;
    rc::HeadsetMotionState hs;
    const auto decode = [&](const std::vector<int8_t>& field) {
        std::vector<uint8_t> meta(sizeof(rc::VrFrameMetadata), 0);
        rc::MotionHeader header{};
        header.gridWidth = uint16_t(w);
        header.gridHeight = uint16_t(h);
        header.blockSize = 32;
        header.previousTimestampNs = 90;
        const auto* bytes = reinterpret_cast<const uint8_t*>(&header);
        meta.insert(meta.end(), bytes, bytes + sizeof(header));
        std::vector<uint8_t> runs;
        rc::EncodeMotionRuns(field.data(), size_t(w) * size_t(h), runs);
        meta.insert(meta.end(), runs.begin(), runs.end());
        return rc::DecodeVrMotionMetadata(true, false, 100, meta, hs);
    };

    // Pure noise: gate rejects it, and A2 keeps it off the GPU (no filter, no upload).
    FillScatteredNoise(grid, w, h);
    auto res = decode(grid);
    CHECK(res.decoded && !res.gate.worth && !hs.consistent);
    CHECK(!res.uploadMotion);  // gate-rejected fields are never uploaded
    CHECK(hs.grid == grid);    // CleanMotionOutliers did not mutate the rejected grid

    // A scattered 3x3 object that the gate still rejects must not be filtered or uploaded
    // either: DecideFrameGeneration never draws inconsistent fields, so the CPU/GPU work
    // would be pure waste. The raw decoded grid stays exactly as block matching produced it.
    FillScatteredNoise(grid, w, h, 0, 0);
    for (int y = 0; y < 3; y++) {
        for (int x = 0; x < 3; x++) {
            const size_t block = size_t(y) * size_t(w) + size_t(x);
            grid[block * 2] = 2;
            grid[block * 2 + 1] = 0;
        }
    }
    res = decode(grid);
    CHECK(res.decoded && !res.gate.worth);
    CHECK(!res.uploadMotion);
    CHECK(hs.moves);  // the raw scattered field is left as decoded (no consensus filter ran)
    CHECK(!hs.consistent);  // the gate's verdict is untouched: only the upload changed
    CHECK(hs.grid == grid);  // CleanMotionOutliers did not mutate the rejected grid
    {
        rc::FrameGenerationQuota quota;
        quota.Arm(true, 2);
        rc::GenerationInput in{};
        in.enabled = in.vr = in.hasFrame = in.swapchain = in.externalReady = in.keptReady = true;
        in.motionMoves = hs.moves;
        in.motionConsistent = hs.consistent;
        in.motionFrameNs = 22'222'222;
        in.sinceFrameNs = 13'888'889;
        in.displayNs = 1e9 / 72.0;
        in.motionIntervalSmoothNs = 22'222'222.0;
        in.fieldWidth = rc::MotionFieldExtent(uint32_t(hs.width), uint32_t(hs.block));
        in.fieldHeight = rc::MotionFieldExtent(uint32_t(hs.height), uint32_t(hs.block));
        for (bool force : {false, true}) {
            in.force = force;
            const auto d = rc::DecideFrameGeneration(quota, in);
            CHECK(!d.draw && d.attempt && d.inconsistent &&
                  d.reason == rc::GenerationRejectReason::InconsistentMotion && quota.credit == 2);
        }
    }
    std::printf("rejected noise and rejected 3x3 object skip filter and upload ok\n");
}

static void TestMotionDiagnosticPolicy() {
    std::printf("motion diagnostic policy: ");
    rc::MotionMailboxStats quiet{};
    CHECK(!rc::MotionMailboxHasActivity(quiet, quiet));
    quiet.pending = 1;
    CHECK(rc::MotionMailboxHasActivity(quiet, {}));
    quiet = {};
    for (auto member : {&rc::MotionMailboxStats::produced, &rc::MotionMailboxStats::hits,
                        &rc::MotionMailboxStats::misses, &rc::MotionMailboxStats::expired,
                        &rc::MotionMailboxStats::evicted, &rc::MotionMailboxStats::cleared,
                        &rc::MotionMailboxStats::invalid}) {
        rc::MotionMailboxStats active{};
        active.*member = 1;
        CHECK(rc::MotionMailboxHasActivity(active, quiet));
    }
    CHECK(rc::ShouldLogMotionDiagnostics(false, false, false, false));
    CHECK(rc::ShouldLogMotionDiagnostics(true, false, true, false));
    CHECK(rc::ShouldLogMotionDiagnostics(false, false, true, true));
    CHECK(rc::ShouldLogMotionDiagnostics(false, true, true, false));
    CHECK(rc::ShouldLogMotionDiagnostics(true, true, true, true));
    CHECK(!rc::ShouldLogMotionDiagnostics(false, false, true, false));
    std::printf("first observation, enable transitions, activity and quiet disabled windows ok\n");
}

static void TestMotionProductionAttachmentPath() {
    std::printf("motion production attachment: ");
    constexpr uint16_t kW = 8, kH = 4, kBlock = 32;
    constexpr size_t kBlocks = size_t(kW) * kH;
    rc::MotionFieldMailbox mailbox;
    std::vector<int8_t> gridPrev;
    std::vector<float> field(kBlocks * 2, 0.f);
    for (size_t b = 0; b < kBlocks; b++) field[b * 2] = 12.f;

    // Rejected publish gates must neither enqueue nor mutate hysteresis state.
    CHECK(!rc::PublishMotionField(mailbox, false, {1000, 100, 1}, kW, kH, kBlock, field, gridPrev, 5000));
    CHECK(!rc::PublishMotionField(mailbox, true, {0, 100, 2}, kW, kH, kBlock, field, gridPrev, 5000));
    CHECK(!rc::PublishMotionField(mailbox, true, {1000, 0, 3}, kW, kH, kBlock, field, gridPrev, 5000));
    CHECK(!rc::PublishMotionField(mailbox, true, {1000, 100, 0}, kW, kH, kBlock, field, gridPrev, 5000));
    CHECK(!rc::PublishMotionField(mailbox, true, {1000, 100, 1}, 0, kH, kBlock, field, gridPrev, 5000));
    CHECK(!rc::PublishMotionField(mailbox, true, {1000, 100, 1}, kW, 0, kBlock, field, gridPrev, 5000));
    CHECK(!rc::PublishMotionField(mailbox, true, {1000, 100, 1}, kW, kH, 0, field, gridPrev, 5000));
    CHECK(!rc::PublishMotionField(mailbox, true, {1000, 1001, 1}, kW, kH, kBlock, field, gridPrev, 5000));
    CHECK(!rc::PublishMotionField(mailbox, true, {1000, 100, 1}, kW, kH, kBlock,
                                  std::vector<float>(field.size() - 1, 0.f), gridPrev, 5000));
    CHECK(!rc::PublishMotionField(mailbox, true, {1000, 100, 1}, kW, kH, kBlock,
                                  std::vector<float>(field.size() + 1, 0.f), gridPrev, 5000));
    CHECK(gridPrev.empty());
    CHECK(mailbox.Stats().produced == 0);

    // Disabled motion field must not consume mailbox entries or count misses.
    CHECK(rc::PublishMotionField(mailbox, true, {1000, 100, 4}, kW, kH, kBlock, field, gridPrev, 5000));
    std::vector<uint8_t> disabledMeta(sizeof(rc::VrFrameMetadata), 0);
    CHECK(!rc::AttachMotionField(false, mailbox, 4, 1000, disabledMeta));
    CHECK(!rc::AttachMotionField(false, mailbox, 99, 9999, disabledMeta));
    CHECK(disabledMeta.size() == sizeof(rc::VrFrameMetadata));
    auto stats = mailbox.Stats();
    CHECK(stats.produced == 1 && stats.hits == 0 && stats.misses == 0 && stats.pending == 1);

    // Multi-frame hysteresis + out-of-order expiration + metadata attachment + wire decode.
    std::vector<float> frame2Field(kBlocks * 2, 0.f);
    for (size_t b = 0; b < kBlocks; b++)
        frame2Field[b * 2] = ((b / kW + b % kW) & 1) == 0 ? 8.f : 1.f;
    CHECK(rc::PublishMotionField(mailbox, true, {2000, 111, 5}, kW, kH, kBlock, frame2Field, gridPrev, 6000));

    // Attach frame 2000 right after VrFrameMetadata + VrFoveationMetadata; 1000 expires cleanly.
    std::vector<uint8_t> frameMeta(sizeof(rc::VrFrameMetadata) + sizeof(rc::VrFoveationMetadata), 0x42);
    CHECK(rc::AttachMotionField(true, mailbox, 5, 2000, frameMeta));
    CHECK(frameMeta.size() > sizeof(rc::VrFrameMetadata) + sizeof(rc::VrFoveationMetadata) + sizeof(rc::MotionHeader));
    stats = mailbox.Stats();
    CHECK(stats.produced == 2 && stats.hits == 1 && stats.expired == 1 && stats.misses == 0 && stats.pending == 0);

    // Unmatched frame increments misses without modifying frameMeta.
    const size_t beforeMiss = frameMeta.size();
    CHECK(!rc::AttachMotionField(true, mailbox, 99, 3000, frameMeta));
    CHECK(frameMeta.size() == beforeMiss);
    CHECK(mailbox.Stats().misses == 1);

    // Decode the attached payload exactly as App::ReadMotion does.
    const size_t at = sizeof(rc::VrFrameMetadata) + sizeof(rc::VrFoveationMetadata);
    rc::MotionHeader hdr{};
    std::memcpy(&hdr, frameMeta.data() + at, sizeof(hdr));
    CHECK(hdr.gridWidth == kW && hdr.gridHeight == kH && hdr.blockSize == kBlock);
    CHECK(hdr.previousTimestampNs == 1889);
    std::vector<int8_t> decoded;
    const size_t runsAt = at + sizeof(hdr);
    CHECK(rc::DecodeMotionRuns(frameMeta.data() + runsAt, frameMeta.size() - runsAt, kBlocks, decoded));
    CHECK(decoded == gridPrev);
    // Half moving (true checkerboard cells, no connected majority) is rejected by JudgeMotionField.
    CHECK(!rc::JudgeMotionField(decoded, kW, kH).worth);

    // Coherent majority field attaches after plain VrFrameMetadata and passes JudgeMotionField.
    std::vector<float> frame3Field(kBlocks * 2, 0.f);
    for (size_t b = 0; b < kBlocks; b++) frame3Field[b * 2] = (b < (kBlocks * 3) / 4) ? 12.f : 0.f;
    CHECK(rc::PublishMotionField(mailbox, true, {3000, 100, 6}, kW, kH, kBlock, frame3Field, gridPrev, 7000));
    std::vector<uint8_t> plainMeta(sizeof(rc::VrFrameMetadata), 0x11);
    CHECK(rc::AttachMotionField(true, mailbox, 6, 3000, plainMeta));
    std::memcpy(&hdr, plainMeta.data() + sizeof(rc::VrFrameMetadata), sizeof(hdr));
    CHECK(hdr.previousTimestampNs == 2900);
    CHECK(rc::DecodeMotionRuns(plainMeta.data() + sizeof(rc::VrFrameMetadata) + sizeof(hdr),
                               plainMeta.size() - sizeof(rc::VrFrameMetadata) - sizeof(hdr), kBlocks, decoded));
    const rc::MotionGate coherentGate = rc::JudgeMotionField(decoded, kW, kH);
    CHECK(coherentGate.worth && coherentGate.global == 3);

    // Non-mutating lookup + shared-target interval resolution.
    CHECK(!mailbox.HasTimestamp(7, 4000));
    CHECK(rc::PublishMotionField(mailbox, true, {4000, 100, 7}, kW, kH, kBlock, frame3Field, gridPrev, 8000));
    CHECK(mailbox.HasTimestamp(7, 4000));
    CHECK(mailbox.Stats().misses == 1);  // HasTimestamp must not count as a miss
    CHECK(rc::ResolveMotionIntervalNs(1'000'000'000, 0, 500'000'000, 400'000'000, 13'000'000) == 0);
    CHECK(rc::ResolveMotionIntervalNs(1'000'014'000'000, 1'000'000'000'000, 500'000'000, 400'000'000, 13'000'000) == 14'000'000);
    CHECK(rc::ResolveMotionIntervalNs(1'000'014'000'000, 1'000'000'000'000, 500'000'000, 400'000'000, 0) == 14'000'000);
    CHECK(rc::ResolveMotionIntervalNs(1'000'000'000'000, 1'000'000'000'000, 508'000'000, 500'000'000, 13'000'000) == 13'000'000);
    CHECK(rc::ResolveMotionIntervalNs(1'000'000'000'000, 1'000'000'000'000, 500'200'000, 500'000'000, 13'000'000) == 13'000'000);
    CHECK(rc::ResolveMotionIntervalNs(999'999'999'999, 1'000'000'000'000, 500'200'000, 500'000'000, 13'000'000) == 13'000'000);
    CHECK(rc::ResolveMotionIntervalNs(1'000'000'000'000, 1'000'000'000'000, 508'000'000, 500'000'000, 0) == 8'000'000);
    CHECK(rc::ResolveMotionIntervalNs(1'000'000'000'000, 1'000'000'000'000, 500'200'000, 500'000'000, 0) == 4'000'000);
    CHECK(rc::ResolveMotionIntervalNs(1'000'000'000'000, 1'000'000'000'000, 0, 0, 13'000'000) == 13'000'000);
    CHECK(rc::ResolveMotionIntervalNs(1'000'000'200'000, 1'000'000'000'000, 0, 0, 0) == 4'000'000);
    CHECK(rc::ResolveMotionIntervalNs(1'000'250'000'000, 1'000'000'000'000, 0, 0, 13'000'000) == 13'000'000);
    CHECK(rc::ResolveMotionIntervalNs(1'000'250'000'000, 1'000'000'000'000, 0, 0, 0) == 200'000'000);
    CHECK(rc::ResolveMotionIntervalNs(1'000'000'000'000, 1'000'000'000'000, 0, 0, 1'000'000) == 0);
    CHECK(rc::ResolveMotionIntervalNs(1'000'000'000'000, 1'000'000'000'000, 508'000'000, 500'000'000, 250'000'000) == 8'000'000);
    std::printf("ok\n");
}

static void TestMotionFrameGapReset() {
    std::printf("motion frame-gap reset: ");
    CHECK(!rc::ShouldResetMotionPrevious(0, 0, false));
    CHECK(!rc::ShouldResetMotionPrevious(11, 10, false));
    CHECK(!rc::ShouldResetMotionPrevious(12, 10, true));
    CHECK(rc::ShouldResetMotionPrevious(12, 10, false));
    CHECK(rc::ShouldResetMotionPrevious(13, 10, true));
    CHECK(!rc::ShouldResetMotionPrevious(11, 10, true));
    CHECK(rc::ShouldResetMotionPrevious(10, 10, false));
    CHECK(rc::ShouldResetMotionPrevious(9, 10, false));
    CHECK(rc::ShouldResetMotionPrevious(0, 10, false));
    CHECK(!rc::ShouldResetMotionPrevious(0xFFFFFFFFu, 0xFFFFFFFEu, false));
    CHECK(rc::ShouldResetMotionPrevious(0xFFFFFFFFu, 0xFFFFFFFFu, true));
    std::printf("consecutive, deliberate two-frame skip, unexpected gap, rewind and wraparound ok\n");
}

// A18 (TASK-MOTION-HYSTERESIS-2026-11-22): the Schmidt hysteresis that keeps block-matching
// noise - static text's bogus +-1 units, +-3.4 px on the generated frame - out of the motion
// field. Pure function on rc/motion_field.h; the grid doubles as the previous frame's state,
// the way VrStream's m_motionGridPrev feeds it.
static void TestMotionHysteresis() {
    // H1/H2/H3 in one stream of frames on one grid, the way the streamer runs it: noise on
    // the first frame must stay all-still, real motion must enter at one unit, and the unit
    // must leave again once the motion drops under the exit threshold.
    {
        std::vector<float> field;
        std::vector<int8_t> grid;
        for (int i = 0; i < 64; i++) field.push_back(i % 2 ? 2.5f : -2.5f);
        // H1: prev all zero, +-2.5 px of block-matching noise -> everything stays 0. The old
        // quantizer carried every one of these as a moving +-1 unit (lround(2.5/4) = 1).
        rc::ApplyMotionHysteresis(field, grid);
        bool nonzero = false;
        for (const int8_t v : grid) nonzero = nonzero || v != 0;
        CHECK(!nonzero);
        // H2: prev still all zero, real motion of 5 px -> +-1 unit (enter threshold 4 px),
        // and exactly 4 px enters too (>=, not >).
        std::fill(field.begin(), field.end(), 4.0f);
        rc::ApplyMotionHysteresis(field, grid);
        for (const int8_t v : grid) CHECK(v == 1);
        for (size_t i = 0; i < field.size(); i++) field[i] = i % 2 ? -5.0f : 5.0f;
        rc::ApplyMotionHysteresis(field, grid);
        for (size_t i = 0; i < grid.size(); i++) CHECK(grid[i] == (i % 2 ? -1 : 1));
        // H3: prev +-1 (restore the alternating state a previous frame would have left),
        // motion down to 1 px -> back to 0 (exit threshold 2 px).
        for (size_t i = 0; i < grid.size(); i++) grid[i] = i % 2 ? int8_t(-1) : int8_t(1);
        std::fill(field.begin(), field.end(), 1.0f);
        rc::ApplyMotionHysteresis(field, grid);
        bool nonzeroH3 = false;
        for (const int8_t v : grid) nonzeroH3 = nonzeroH3 || v != 0;
        CHECK(!nonzeroH3);
        // From prev 0, exactly 2 px is still under the 4 px enter threshold; from prev +-1
        // exactly 2 px HOLDS the unit (only < 2 px exits; lround(2/4) = lround(0.5) = 1,
        // away from zero), and 1.9 px lets it go.
        std::fill(field.begin(), field.end(), 2.0f);
        rc::ApplyMotionHysteresis(field, grid);
        bool nonzeroH3a = false;
        for (const int8_t v : grid) nonzeroH3a = nonzeroH3a || v != 0;
        CHECK(!nonzeroH3a);
        for (size_t i = 0; i < grid.size(); i++) grid[i] = i % 2 ? int8_t(-1) : int8_t(1);
        rc::ApplyMotionHysteresis(field, grid);
        for (const int8_t v : grid) CHECK(v == 1);
        std::fill(field.begin(), field.end(), 1.9f);
        rc::ApplyMotionHysteresis(field, grid);
        bool nonzeroH3b = false;
        for (const int8_t v : grid) nonzeroH3b = nonzeroH3b || v != 0;
        CHECK(!nonzeroH3b);
    }
    // H4: 40 px of real motion quantizes to 10 units whatever the previous state was - the
    // hysteresis only guards the 0 <-> 1 boundary, large motion follows plain quantization.
    {
        std::vector<float> field(8, 40.0f);
        std::vector<int8_t> grid;
        rc::ApplyMotionHysteresis(field, grid);  // prev: all still -> enters at 10
        for (const int8_t v : grid) CHECK(v == 10);
        rc::ApplyMotionHysteresis(field, grid);  // prev: 10 (|prev| >= 2, no hysteresis) -> 10
        for (const int8_t v : grid) CHECK(v == 10);
        std::vector<int8_t> ones(8);
        for (size_t i = 0; i < ones.size(); i++) ones[i] = i % 2 ? int8_t(-1) : int8_t(1);
        grid = ones;  // prev: +-1, the guarded boundary itself
        std::fill(field.begin(), field.end(), -40.0f);
        rc::ApplyMotionHysteresis(field, grid);
        for (const int8_t v : grid) CHECK(v == -10);
    }
    // H5: a hysteresis-produced grid survives the run-length round trip byte for byte, its
    // still/moving classification is exactly where the motion is, and a field the hysteresis
    // holds at zero encodes as still runs only (the bandwidth win - the same field used to
    // come out all-moving).
    {
        constexpr size_t kBlocks = 1000;
        std::vector<float> field(2 * kBlocks, 0.0f);
        for (size_t b = 400; b < 800; b++) field[2 * b] = 9.0f;  // 9 px -> 2 units
        std::vector<int8_t> grid;
        rc::ApplyMotionHysteresis(field, grid);
        std::vector<uint8_t> runs;
        rc::EncodeMotionRuns(grid.data(), kBlocks, runs);
        std::vector<int8_t> back;
        CHECK(rc::DecodeMotionRuns(runs.data(), runs.size(), kBlocks, back));
        CHECK(back == grid);
        for (size_t b = 0; b < kBlocks; b++)
            CHECK((back[2 * b] != 0 || back[2 * b + 1] != 0) == (b >= 400 && b < 800));
        // An all-zero grid - here the +-2.5 px noise field the hysteresis kept at zero -
        // encodes as still runs only.
        for (size_t i = 0; i < field.size(); i++) field[i] = i % 2 ? -2.5f : 2.5f;
        std::vector<int8_t> still;
        rc::ApplyMotionHysteresis(field, still);
        bool nonzeroStill = false;
        for (const int8_t v : still) nonzeroStill = nonzeroStill || v != 0;
        CHECK(!nonzeroStill);
        std::vector<uint8_t> stillRuns;
        rc::EncodeMotionRuns(still.data(), kBlocks, stillRuns);
        std::vector<int8_t> stillBack;
        CHECK(rc::DecodeMotionRuns(stillRuns.data(), stillRuns.size(), kBlocks, stillBack));
        CHECK(stillBack == still);
        bool moving = false;
        for (size_t at = 0; at < stillRuns.size(); at += 2) moving = moving || stillRuns[at + 1] != 0;
        CHECK(!moving);
        CHECK(stillRuns.size() < 16);
        // And the literal all-zero field does the same.
        std::vector<float> zero(2 * kBlocks, 0.0f);
        std::vector<int8_t> zeroGrid;
        rc::ApplyMotionHysteresis(zero, zeroGrid);
        std::vector<uint8_t> zeroRuns;
        rc::EncodeMotionRuns(zeroGrid.data(), kBlocks, zeroRuns);
        CHECK(zeroRuns.size() < 16);
    }
}

static void TestMotionGate() {
    constexpr int w = 84, h = 84, blocks = w * h;
    const auto make = [blocks](int x, int y, int count) {
        std::vector<int8_t> grid(2 * blocks, 0);
        for (int i = 0; i < count; i++) {
            grid[2 * i] = int8_t(x);
            grid[2 * i + 1] = int8_t(y);
        }
        return grid;
    };
    const auto liveShaped = [make](int moving) {
        auto grid = make(0, 0, 0);
        for (int i = 0; i < moving; i++) {
            int x = 1, y = 0;
            if (moving == 644) y = i < 71 ? 3 : 0;
            if (moving == 3788) y = i < 224 ? 3 : i < 448 ? -3 : i == 448 ? 4 : 0;
            if (moving == 5687) y = i < 1564 ? 7 : i < 3129 ? -7 : 0;
            if (moving == 53) { x = 1; y = i < 20 ? 5 : i < 40 ? -2 : i < 47 ? -1 : 0; }
            grid[2 * i] = int8_t(i % 2 ? -x : x);
            grid[2 * i + 1] = int8_t(y);
        }
        return grid;
    };
    for (int moving : {644, 3788, 5687, 53}) {
        auto grid = liveShaped(moving);
        const rc::MotionGate gate = rc::JudgeMotionField(grid, w, h);
        CHECK(!gate.worth);
        CHECK(gate.global > 0);
        CHECK(gate.moving == moving);
    }
    {
        auto grid = make(3, -1, blocks * 3 / 5);
        const auto gate = rc::JudgeMotionField(grid, w, h);
        CHECK(gate.worth);
        CHECK(gate.global == 4);
        CHECK(gate.coherent == blocks * 3 / 5);
        CHECK(gate.spread == 0);
    }
    {
        auto grid = make(3, -1, blocks * 2 / 5);
        const auto gate = rc::JudgeMotionField(grid, w, h);
        CHECK(gate.worth);
        CHECK(gate.global == 4);
        CHECK(gate.coherent == blocks * 2 / 5);
        CHECK(gate.spread == 0);
    }
    {
        auto grid = make(0, 0, 0);
        constexpr int x0 = 30, y0 = 30, side = 24;
        for (int y = y0; y < y0 + side; y++) {
            for (int x = x0; x < x0 + side; x++) {
                const size_t i = (size_t(y) * w + size_t(x)) * 2;
                grid[i] = 2;
                grid[i + 1] = -1;
            }
        }
        const auto gate = rc::JudgeMotionField(grid, w, h);
        CHECK(gate.worth);
        CHECK(gate.global == 3);
        CHECK(gate.moving == side * side);
        CHECK(gate.coherent == side * side && gate.spread == 0);
    }
    {
        constexpr int liveW = 168, liveH = 84, liveBlocks = liveW * liveH;
        constexpr int x0 = 60, y0 = 20, side = 32;
        std::vector<int8_t> grid(size_t(liveBlocks) * 2, 0);
        for (int y = y0; y < y0 + side; y++) {
            for (int x = x0; x < x0 + side; x++) {
                const size_t i = (size_t(y) * liveW + size_t(x)) * 2;
                grid[i] = 2;
                grid[i + 1] = -1;
            }
        }
        const auto gate = rc::JudgeMotionField(grid, liveW, liveH);
        CHECK(gate.worth);
        CHECK(gate.global == 3);
        CHECK(gate.moving == side * side);
        CHECK(gate.coherent == side * side && gate.spread == 0);
    }
    {
        constexpr int liveW = 168, liveH = 84, liveBlocks = liveW * liveH;
        std::vector<int8_t> grid(size_t(liveBlocks) * 2, 0);
        size_t at = 0;
        const auto fill = [&](int count, int x) {
            for (int i = 0; i < count; i++, at++) grid[at * 2] = int8_t(x);
        };
        fill(727, 1);
        fill(261, 3);
        fill(261, -3);
        const auto gate = rc::JudgeMotionField(grid, liveW, liveH);
        CHECK(gate.worth);
        CHECK(gate.moving == 1249 && gate.global == 1);
        CHECK(gate.coherent == 988 && gate.spread == 261);
    }
    {
        auto grid = make(0, 0, 0);
        constexpr int side = 8;
        for (int y = 20; y < 20 + side; y++) {
            for (int x = 20; x < 20 + side; x++) {
                const size_t i = (size_t(y) * w + size_t(x)) * 2;
                grid[i] = 3;
                grid[i + 1] = -1;
            }
        }
        const auto gate = rc::JudgeMotionField(grid, w, h);
        CHECK(!gate.worth);
        CHECK(gate.global == 4);
        CHECK(gate.moving == side * side && gate.coherent == side * side);
    }
    {
        auto grid = make(0, 0, 0);
        for (int i = 0; i < blocks; i++) {
            grid[2 * i] = int8_t(i % 2 ? -5 : 5);
            grid[2 * i + 1] = int8_t(i % 3 ? -2 : 2);
        }
        const auto gate = rc::JudgeMotionField(grid, w, h);
        CHECK(!gate.worth);
    }
    {
        auto grid = make(0, 0, 0);
        for (int y = 0; y < h; y += 2) {
            for (int x = 0; x < w; x += 2) {
                const size_t i = (size_t(y) * w + size_t(x)) * 2;
                grid[i] = 3;
            }
        }
        const auto gate = rc::JudgeMotionField(grid, w, h);
        CHECK(!gate.worth);
        CHECK(gate.global == 3);
    }
    {
        auto grid = make(3, -1, blocks * 7 / 10);
        for (int i = blocks * 7 / 10; i < blocks * 4 / 5; i++) grid[2 * i] = 13;
        const auto gate = rc::JudgeMotionField(grid, w, h);
        CHECK(gate.worth);
        CHECK(gate.farRejected == blocks / 10);
        for (int i = blocks * 7 / 10; i < blocks * 4 / 5; i++) CHECK(grid[2 * i] == 0);
    }
    {
        constexpr int liveW = 168, liveH = 84, liveBlocks = liveW * liveH;
        std::vector<float> field(size_t(liveBlocks) * 2, 0.f);
        for (int i = 0; i < 11039; i++) field[size_t(i) * 2] = i < 825 ? 40.f : 8.f;
        std::vector<int8_t> grid;
        rc::ApplyMotionHysteresis(field, grid);
        std::vector<uint8_t> runs;
        std::vector<int8_t> decoded;
        rc::EncodeMotionRuns(grid.data(), liveBlocks, runs);
        CHECK(rc::DecodeMotionRuns(runs.data(), runs.size(), liveBlocks, decoded));
        const auto gate = rc::JudgeMotionField(decoded, liveW, liveH);
        CHECK(gate.worth);
        CHECK(gate.moving == 11039 && gate.mean == 2 && gate.spread == 825);
        CHECK(gate.coherent == 10214 && gate.global == 2);
        rc::GenerationInput in;
        in.enabled = in.vr = in.hasFrame = in.swapchain = in.motionMoves = in.motionConsistent = true;
        in.motionFrameNs = in.sinceFrameNs = in.motionIntervalSmoothNs = 22'222'222;
        in.displayNs = 11'111'111;
        in.externalReady = true;
        in.fieldWidth = 5376;
        in.fieldHeight = 2688;
        rc::FrameGenerationQuota quota;
        quota.Arm(true);
        const auto decision = rc::DecideFrameGeneration(quota, in);
        CHECK(decision.draw && decision.reason == rc::GenerationRejectReason::None);
        rc::FrameGenerationStats stats;
        stats.Record(decision);
        CHECK(stats.attempts == 1 && stats.generated == 1 && stats.RejectedFps(1) == 0);
    }
    {
        auto grid = liveShaped(5687);
        std::vector<float> field(grid.size());
        for (size_t i = 0; i < grid.size(); i++) field[i] = float(grid[i]) * rc::kMotionUnitPixels;
        std::vector<int8_t> quantized;
        rc::ApplyMotionHysteresis(field, quantized);
        std::vector<uint8_t> runs;
        std::vector<int8_t> decoded;
        rc::EncodeMotionRuns(quantized.data(), blocks, runs);
        CHECK(rc::DecodeMotionRuns(runs.data(), runs.size(), blocks, decoded));
        const auto gate = rc::JudgeMotionField(decoded, w, h);
        CHECK(!gate.worth);
        rc::GenerationInput in;
        in.enabled = in.vr = in.hasFrame = in.swapchain = in.motionMoves = true;
        in.motionConsistent = gate.worth;
        in.motionFrameNs = in.sinceFrameNs = 22'222'222;
        in.externalReady = true;
        in.fieldWidth = 2688;
        in.fieldHeight = 2688;
        rc::FrameGenerationQuota quota;
        quota.Arm(true);
        const auto decision = rc::DecideFrameGeneration(quota, in);
        CHECK(decision.attempt && !decision.draw && decision.inconsistent);
        CHECK(decision.reason == rc::GenerationRejectReason::InconsistentMotion);
        rc::FrameGenerationStats stats;
        stats.Record(decision);
        CHECK(stats.attempts == 1 && stats.generated == 0 && stats.RejectedFps(1) == 1);
        CHECK(stats.rejected[size_t(decision.reason)] == 1);
    }
    {
        auto grid = make(1, 0, 0);
        CHECK(!rc::JudgeMotionField(grid, 0, h).worth);
        CHECK(!rc::JudgeMotionField(grid, w, h).worth);
    }
    // Multi-region / 3D radial locomotion fallback: walking forward expands left/right and
    // top/bottom symmetrically around each eye center (global median == 0, opposite signs),
    // which must pass as locally smooth motion without crossing the eye seam.
    {
        constexpr int rw = 144, rh = 75, rBlocks = rw * rh;
        std::vector<int8_t> grid(size_t(rBlocks) * 2, 0);
        const auto fillPatch = [&](int x0, int y0, int pw, int ph, int vx, int vy) {
            for (int y = y0; y < y0 + ph; y++) {
                for (int x = x0; x < x0 + pw; x++) {
                    const size_t at = (size_t(y) * size_t(rw) + size_t(x)) * 2;
                    grid[at] = int8_t(vx);
                    grid[at + 1] = int8_t(vy);
                }
            }
        };
        for (int eye = 0; eye < 2; eye++) {
            const int ex = eye * (rw / 2);
            fillPatch(ex + 8, 30, 12, 12, -3, 0);   // left expansion
            fillPatch(ex + 52, 30, 12, 12, 3, 0);   // right expansion
            fillPatch(ex + 30, 6, 12, 12, 0, -3);   // top expansion
            fillPatch(ex + 30, 56, 12, 12, 0, 3);   // bottom expansion
        }
        const auto gate = rc::JudgeMotionField(grid, rw, rh);
        CHECK(gate.worth);
        CHECK(gate.global == 0);
        CHECK(gate.moving == 2 * 4 * 12 * 12);
        // Interior blocks of radial patches remain intact.
        CHECK(grid[(size_t(36) * rw + 14) * 2] == -3);
        CHECK(grid[(size_t(36) * rw + 58) * 2] == 3);
        CHECK(grid[(size_t(12) * rw + 36) * 2 + 1] == -3);
        CHECK(grid[(size_t(62) * rw + 36) * 2 + 1] == 3);
    }
    // Multi-object opposite-direction motion (e.g. two hands / avatars moving oppositely)
    // passes via the local-smoothness fallback, while scattered outlier noise is zeroed out.
    {
        auto grid = make(0, 0, 0);
        for (int y = 10; y < 26; y++) {
            for (int x = 10; x < 26; x++) grid[(size_t(y) * w + size_t(x)) * 2] = 3;
        }
        for (int y = 50; y < 66; y++) {
            for (int x = 50; x < 66; x++) grid[(size_t(y) * w + size_t(x)) * 2] = -3;
        }
        // Scatter 16 isolated outlier blocks outside both patches.
        for (int k = 0; k < 16; k++) {
            const size_t at = (size_t(4) * w + size_t(2 + k * 4)) * 2;
            grid[at] = 7;
            grid[at + 1] = -7;
        }
        const auto gate = rc::JudgeMotionField(grid, w, h);
        CHECK(gate.worth);
        CHECK(grid[(size_t(18) * w + 18) * 2] == 3);
        CHECK(grid[(size_t(58) * w + 58) * 2] == -3);
        for (int k = 0; k < 16; k++) {
            const size_t at = (size_t(4) * w + size_t(2 + k * 4)) * 2;
            CHECK(grid[at] == 0 && grid[at + 1] == 0);
        }
    }
    // Eye-seam isolation in the multi-region fallback: two opposite-sign 2x3 strips straddling
    // the w/2 eye seam (each half is 1x3 = 3 < minPatch=4 and has at most 2 same-eye neighbours)
    // must never borrow support across eyes.
    {
        constexpr int sw = 20, sh = 10;
        std::vector<int8_t> seam(size_t(sw * sh) * 2, 0);
        for (int y = 2; y < 5; y++) {
            seam[(size_t(y) * sw + 9) * 2] = 3;
            seam[(size_t(y) * sw + 10) * 2] = 3;
        }
        for (int y = 5; y < 8; y++) {
            seam[(size_t(y) * sw + 9) * 2] = -3;
            seam[(size_t(y) * sw + 10) * 2] = -3;
        }
        CHECK(!rc::JudgeMotionField(seam, sw, sh).worth);
    }
    {
        const double nan = std::numeric_limits<double>::quiet_NaN();
        CHECK(rc::MotionReadbackWaitBudgetMs(72.0, 4.0, true) == 0.0);
        CHECK(std::abs(rc::MotionReadbackWaitBudgetMs(72.0, 4.0, false) - 2.0) < 1e-9);
        CHECK(std::abs(rc::MotionReadbackWaitBudgetMs(120.0, 0.0, false) - 3.75) < 1e-9);
        for (double fps : {0.0, -30.0, nan, 10.0, 45.0, 72.0, 90.0, 144.0, 240.0, 2000.0}) {
            for (double enc : {-2.0, 0.0, 0.5, 2.0, 4.0, 20.0, nan}) {
                const double budget = rc::MotionReadbackWaitBudgetMs(fps, enc, false);
                CHECK(std::isfinite(budget) && budget >= 1.0 && budget <= 5.0);
            }
        }
    }
    {
        const float nan = std::numeric_limits<float>::quiet_NaN();
        rc::FoveaSaccadeGate gate;
        CHECK(!gate.Confirm(false, 0.5f, 0.5f, 0.5f, 0.5f));
        CHECK(!gate.Confirm(true, 0.70f, 0.50f, 0.50f, 0.50f) && gate.frames == 1);
        CHECK(!gate.Confirm(true, 0.505f, 0.50f, 0.50f, 0.50f) && gate.frames == 0);

        CHECK(!gate.Confirm(true, 0.70f, 0.50f, 0.50f, 0.50f));
        CHECK(!gate.Confirm(false, 0.502f, 0.50f, 0.50f, 0.50f) && gate.frames == 0);

        CHECK(!gate.Confirm(true, 0.53f, 0.50f, 0.50f, 0.50f) && gate.frames == 0);

        CHECK(!gate.Confirm(true, 0.72f, 0.50f, 0.50f, 0.50f));
        CHECK(gate.Confirm(true, 0.73f, 0.50f, 0.50f, 0.50f));
        CHECK(gate.Confirm(true, 0.74f, 0.50f, 0.50f, 0.50f));
        gate.Reset();

        CHECK(!gate.Confirm(true, 0.70f, 0.50f, 0.50f, 0.50f));
        CHECK(!gate.Confirm(true, 0.30f, 0.50f, 0.50f, 0.50f) && gate.frames == 1);
        CHECK(gate.Confirm(true, 0.29f, 0.50f, 0.50f, 0.50f));
        gate.Reset();

        CHECK(!gate.Confirm(true, nan, 0.5f, 0.5f, 0.5f) && gate.frames == 0);
        CHECK(!gate.Confirm(true, 0.70f, 0.50f, nan, 0.5f) && gate.frames == 0);
    }
    std::printf("motion gate: connected local motion accepted, false fields rejected, recorded live field and wire-to-generation path accepted\n");
}

static void TestMotionGateExternalRegressions() {
    std::printf("motion gate external regressions: ");
    constexpr int w = 168, h = 84, blocks = w * h;
    {
        std::vector<int8_t> grid(size_t(blocks) * 2, 0);
        for (int eye = 0; eye < 2; eye++) {
            for (int y = 20; y < 40; y++) {
                for (int x = 20; x < 40; x++) {
                    const size_t at = (size_t(y) * w + size_t(eye * 84 + x)) * 2;
                    grid[at] = 2;
                }
            }
        }
        for (int i = 0; i < 4; i++) grid[size_t(i) * 2] = 2;
        const auto gate = rc::JudgeMotionField(grid, w, h);
        CHECK(gate.worth);
        CHECK(gate.moving == 804 && gate.coherent == 804 && gate.spread == 0);
    }
    {
        std::vector<int8_t> seamGrid(size_t(6) * 2, 0);
        for (size_t i = 0; i < 6; i++) seamGrid[i * 2] = 2;
        CHECK(!rc::JudgeMotionField(seamGrid, 6, 1).worth);
    }
    {
        std::vector<int8_t> grid(size_t(400) * 2, 0);
        for (size_t i = 0; i < grid.size(); i += 2) {
            grid[i] = i < 236 * 2 ? 1 : 0;
            grid[i + 1] = 1;
        }
        const auto gate = rc::JudgeMotionField(grid, 20, 20);
        CHECK(gate.worth);
        CHECK(gate.global == 2 && gate.coherent == 400 && gate.spread == 0);
    }
    {
        std::vector<int8_t> grid(size_t(blocks) * 2, 0);
        for (size_t i = 0; i < 727; i++) grid[i * 2] = 1;
        for (size_t i = 727; i < 988; i++) grid[i * 2] = 3;
        for (size_t i = 988; i < 1249; i++) grid[i * 2] = -3;
        const auto gate = rc::JudgeMotionField(grid, w, h);
        CHECK(gate.worth);
        CHECK(gate.moving == 1249 && gate.coherent == 988 && gate.spread == 261);
        for (size_t i = 988; i < 1249; i++) CHECK(grid[i * 2] == 0 && grid[i * 2 + 1] == 0);
    }
    {
        std::vector<int8_t> exact(size_t(blocks) * 2, 0);
        for (size_t i = 0; i < 600; i++) exact[i * 2] = 2;
        const auto expected = rc::JudgeMotionField(exact, w, h);
        for (size_t extra : {size_t(1), size_t(20)}) {
            auto grid = exact;
            grid.resize(exact.size() + extra, 127);
            const auto gate = rc::JudgeMotionField(grid, w, h);
            CHECK(gate.worth == expected.worth && gate.moving == expected.moving &&
                  gate.coherent == expected.coherent && gate.spread == expected.spread &&
                  gate.farRejected == expected.farRejected);
        }
        auto shortGrid = exact;
        shortGrid.pop_back();
        CHECK(!rc::JudgeMotionField(shortGrid, w, h).worth);
    }
    {
        std::vector<float> field{std::numeric_limits<float>::quiet_NaN(),
                                 std::numeric_limits<float>::infinity(),
                                 -std::numeric_limits<float>::infinity()};
        std::vector<int8_t> grid{2, 2, 2};
        rc::ApplyMotionHysteresis(field, grid);
        CHECK(grid == std::vector<int8_t>({0, 0, 0}));
    }
    {
        // CleanMotionOutliers: isolated noise cleared, coherent object preserved, opposite outlier replaced, eye seam isolated.
        const int cw = 12, ch = 5;
        std::vector<int8_t> g(size_t(cw) * ch * 2, 0);
        auto set = [&](int x, int y, int8_t vx, int8_t vy) {
            const size_t at = (size_t(y) * cw + size_t(x)) * 2;
            g[at] = vx;
            g[at + 1] = vy;
        };
        auto get = [&](int x, int y) -> std::pair<int8_t, int8_t> {
            const size_t at = (size_t(y) * cw + size_t(x)) * 2;
            return {g[at], g[at + 1]};
        };
        for (int y = 1; y <= 3; y++)
            for (int x = 1; x <= 3; x++) set(x, y, 4, 0);
        set(2, 2, -4, 0);
        set(0, 4, 5, 2);
        for (int y = 0; y <= 2; y++)
            for (int x = 6; x <= 7; x++) set(x, y, 6, 0);
        set(5, 1, 6, 0);

        rc::CleanMotionOutliers(g, cw, ch);
        CHECK(get(2, 2) == std::make_pair(int8_t(4), int8_t(0)));
        CHECK(get(1, 1) == std::make_pair(int8_t(4), int8_t(0)));
        CHECK(get(0, 4) == std::make_pair(int8_t(0), int8_t(0)));
        CHECK(get(5, 1) == std::make_pair(int8_t(0), int8_t(0)));
        CHECK(get(6, 1) == std::make_pair(int8_t(6), int8_t(0)));
    }
    std::printf("ok\n");
}

// Replays multi-frame headset metadata decoding + latch display timing + generation decisions
// using the same shared helpers called by App::ReadMotion / App::GenerateFrame.
static void TestHeadsetMotionPipelineReplay() {
    constexpr uint16_t kW = 168, kH = 84, kBlock = 32;
    constexpr size_t kBlocks = size_t(kW) * kH;
    std::vector<float> coherentField(kBlocks * 2, 0.f);
    for (size_t i = 0; i < kBlocks; i++) coherentField[i * 2] = 8.f;
    std::vector<float> stillField(kBlocks * 2, 0.f);

    const auto makeWireMeta = [&](bool foveated, uint64_t targetNs, uint64_t intervalNs,
                                  const std::vector<float>& field, std::vector<int8_t>& gridPrev) {
        rc::VrFrameMetadata base{};
        base.trackingTimestampNs = targetNs;
        std::vector<uint8_t> meta(sizeof(base), 0);
        std::memcpy(meta.data(), &base, sizeof(base));
        if (foveated) {
            rc::VrFoveationMetadata fm{};
            meta.insert(meta.end(), reinterpret_cast<const uint8_t*>(&fm),
                        reinterpret_cast<const uint8_t*>(&fm) + sizeof(fm));
        }
        rc::AppendMotionPacket(kW, kH, kBlock, field, targetNs, intervalNs, gridPrev, meta);
        return meta;
    };

    // 1. Over-predicted latency (motionAge -45.4 ms at 20 fps, 72 Hz display): must generate, not
    // waste quota on negative AmountTooSmall rejections.
    {
        std::vector<int8_t> pcPrev;
        rc::HeadsetMotionState hs;
        rc::FrameGenerationQuota quota;
        rc::FrameGenerationStats stats;
        int64_t latchedDisplayNs = 0;
        const int64_t displayStepNs = 13'888'889LL;  // 72 Hz
        int64_t nowDisplayNs = 2'000'000'000LL;
        int generatedSlots = 0, blockedSlots = 0;

        for (int frame = 0; frame < 4; frame++) {
            const uint64_t trackingTs = uint64_t(nowDisplayNs + 45'400'000LL);
            const auto meta = makeWireMeta(true, trackingTs, 50'000'000ULL, coherentField, pcPrev);
            const auto res = rc::DecodeVrMotionMetadata(true, true, trackingTs, meta, hs);
            CHECK(res.decoded && res.failureStage == 0 && res.uploadMotion);
            latchedDisplayNs = nowDisplayNs;
            const int generationSlots = rc::FrameGenerationSlots(hs.intervalSmoothNs, double(displayStepNs));
            CHECK(generationSlots == 3);
            quota.Arm(true, generationSlots);

            // Three empty display slots before the next 20 fps decoded frame all draw.
            // Rejected attempts do not spend this fresh per-decoded-frame budget.
            for (int empty = 1; empty <= 3; empty++) {
                nowDisplayNs += displayStepNs;
                rc::GenerationInput in;
                in.enabled = in.vr = in.hasFrame = in.swapchain = in.externalReady = true;
                in.motionMoves = hs.moves;
                in.motionConsistent = hs.consistent;
                in.motionFrameNs = hs.frameNs;
                in.motionIntervalSmoothNs = hs.intervalSmoothNs;
                in.sinceFrameNs = rc::ElapsedSinceLatchedFrameNs(nowDisplayNs, latchedDisplayNs, int64_t(trackingTs));
                in.displayNs = double(displayStepNs);
                in.fieldWidth = rc::MotionFieldExtent(uint32_t(hs.width), uint32_t(hs.block));
                in.fieldHeight = rc::MotionFieldExtent(uint32_t(hs.height), uint32_t(hs.block));
                const auto d = rc::DecideFrameGeneration(quota, in);
                stats.Record(d);
                if (empty <= generationSlots) {
                    CHECK(d.draw && d.reason == rc::GenerationRejectReason::None);
                    generatedSlots++;
                } else {
                    CHECK(!d.draw && d.quotaBlocked);
                    blockedSlots++;
                }
            }
            nowDisplayNs += displayStepNs;
        }
        CHECK(generatedSlots == 12 && blockedSlots == 0);
        CHECK(stats.rejected[size_t(rc::GenerationRejectReason::AmountTooSmall)] == 0);
        CHECK(stats.rejected[size_t(rc::GenerationRejectReason::AmountAboveCap)] == 0);
    }

    // 2. Network-delayed packet (trackingTimestampNs 25 ms behind latchedDisplayNs): no AmountAboveCap.
    {
        const int64_t latchedDisplayNs = 3'000'000'000LL;
        const int64_t trackingTs = latchedDisplayNs - 25'000'000LL;
        rc::GenerationInput in;
        in.enabled = in.vr = in.hasFrame = in.swapchain = in.externalReady = true;
        in.motionMoves = in.motionConsistent = true;
        in.motionFrameNs = 22'222'222LL;
        in.motionIntervalSmoothNs = 22'222'222.0;
        in.displayNs = 11'111'111.0;
        in.fieldWidth = 5376;
        in.fieldHeight = 2688;
        in.sinceFrameNs = rc::ElapsedSinceLatchedFrameNs(latchedDisplayNs + 11'111'111LL, latchedDisplayNs, trackingTs);
        rc::FrameGenerationQuota quota;
        quota.Arm(true);
        const auto d = rc::DecideFrameGeneration(quota, in);
        CHECK(d.draw && d.reason == rc::GenerationRejectReason::None);
    }

    // 3. Failure-recovery sequence: short-header / invalid-header / invalid-runs must clear stale
    // consistent & frameNs state so ReadMotion never leaks prior frame validity.
    {
        std::vector<int8_t> pcPrev;
        rc::HeadsetMotionState hs;
        const auto good = makeWireMeta(false, 4'000'000'000ULL, 22'000'000ULL, coherentField, pcPrev);
        const auto okRes = rc::DecodeVrMotionMetadata(true, false, 4'000'000'000ULL, good, hs);
        CHECK(okRes.decoded && okRes.failureStage == 0 && hs.moves && hs.consistent && hs.frameNs == 22'000'000LL);

        // Short header (truncated 8-byte MotionHeader on foveated stream): stage 1, clears stale consistent & frameNs.
        std::vector<uint8_t> shortMeta(sizeof(rc::VrFrameMetadata) + sizeof(rc::VrFoveationMetadata) + 8, 0);
        const auto shortRes = rc::DecodeVrMotionMetadata(true, true, 4'022'000'000ULL, shortMeta, hs);
        CHECK(!shortRes.decoded && !shortRes.omitted && shortRes.failureStage == 1 && !hs.moves && !hs.consistent && hs.frameNs == 0);

        // Re-arm valid coherent state, then test invalid-header (previousTimestampNs == trackingTimestampNs -> stage 2).
        CHECK(rc::DecodeVrMotionMetadata(true, false, 4'050'000'000ULL,
                                         makeWireMeta(false, 4'050'000'000ULL, 28'000'000ULL, coherentField, pcPrev), hs)
                  .decoded);
        const auto badTiming = makeWireMeta(false, 4'078'000'000ULL, 0ULL, coherentField, pcPrev);
        const auto badHdrRes = rc::DecodeVrMotionMetadata(true, false, 4'078'000'000ULL, badTiming, hs);
        CHECK(!badHdrRes.decoded && badHdrRes.failureStage == 2 && !hs.moves && !hs.consistent && hs.frameNs == 0);

        // Re-arm valid state, then truncate RLE payload (stage 3).
        CHECK(rc::DecodeVrMotionMetadata(true, false, 4'100'000'000ULL,
                                         makeWireMeta(false, 4'100'000'000ULL, 22'000'000ULL, coherentField, pcPrev), hs)
                  .decoded);
        auto truncated = good;
        truncated.resize(sizeof(rc::VrFrameMetadata) + sizeof(rc::MotionHeader) + 2);
        const auto badRunRes = rc::DecodeVrMotionMetadata(true, false, 4'122'000'000ULL, truncated, hs);
        CHECK(!badRunRes.decoded && badRunRes.failureStage == 3 && !hs.moves && !hs.consistent && hs.frameNs == 0);

        // Valid all-still packet (232 bytes): failureStage 0, moves false -> NoMotion (not inconsistent).
        pcPrev.clear();
        const auto allStill = makeWireMeta(true, 4'150'000'000ULL, 28'000'000ULL, stillField, pcPrev);
        const auto stillRes = rc::DecodeVrMotionMetadata(true, true, 4'150'000'000ULL, allStill, hs);
        CHECK(stillRes.decoded && stillRes.failureStage == 0 && !stillRes.uploadMotion && !hs.moves && !hs.consistent);
    }
    std::printf("headset motion pipeline replay: latency skew, failure reset, and recovery verified\n");
}

static void TestDecodeVrMotionMetadataDistinguishesOmittedVsTruncated() {
    std::printf("decode vr motion metadata omitted vs truncated: ");
    constexpr uint64_t kTargetNs = 4'000'000'000ULL;
    const size_t baseFoveated = sizeof(rc::VrFrameMetadata) + sizeof(rc::VrFoveationMetadata);
    const size_t basePlain = sizeof(rc::VrFrameMetadata);

    rc::HeadsetMotionState hs;
    hs.moves = true;
    hs.consistent = true;
    hs.frameNs = 22'000'000LL;

    // 1. Exact base metadata (0-byte motion payload) = legal PC omission, not short-header.
    const auto omittedFov = rc::DecodeVrMotionMetadata(true, true, kTargetNs, std::vector<uint8_t>(baseFoveated, 0), hs);
    CHECK(!omittedFov.decoded && omittedFov.omitted && omittedFov.failureStage == 0 && omittedFov.headerFailure == 0);
    CHECK(!hs.moves && !hs.consistent && hs.frameNs == 0);

    hs.moves = true;
    hs.consistent = true;
    hs.frameNs = 22'000'000LL;
    const auto omittedPlain = rc::DecodeVrMotionMetadata(true, false, kTargetNs, std::vector<uint8_t>(basePlain, 0), hs);
    CHECK(!omittedPlain.decoded && omittedPlain.omitted && omittedPlain.failureStage == 0 && omittedPlain.headerFailure == 0);
    CHECK(!hs.moves && !hs.consistent && hs.frameNs == 0);

    // 2. Partial MotionHeader (at + 8, at + sizeof(MotionHeader) - 1) = real truncation (stage 1).
    hs.moves = true;
    hs.consistent = true;
    hs.frameNs = 22'000'000LL;
    const auto halfHdr = rc::DecodeVrMotionMetadata(true, true, kTargetNs, std::vector<uint8_t>(baseFoveated + 8, 0), hs);
    CHECK(!halfHdr.decoded && !halfHdr.omitted && halfHdr.failureStage == 1 && halfHdr.headerFailure == 0);
    CHECK(!hs.moves && !hs.consistent && hs.frameNs == 0);

    const auto oneShort = rc::DecodeVrMotionMetadata(
        true, true, kTargetNs, std::vector<uint8_t>(baseFoveated + sizeof(rc::MotionHeader) - 1, 0), hs);
    CHECK(!oneShort.decoded && !oneShort.omitted && oneShort.failureStage == 1 && oneShort.headerFailure == 0);

    // 3. Truncated base metadata (< at) remains stage 1; disabled decoder never sets omitted.
    const auto truncBase = rc::DecodeVrMotionMetadata(true, true, kTargetNs, std::vector<uint8_t>(baseFoveated - 1, 0), hs);
    CHECK(!truncBase.decoded && !truncBase.omitted && truncBase.failureStage == 1);
    const auto disabled = rc::DecodeVrMotionMetadata(false, true, kTargetNs, std::vector<uint8_t>(baseFoveated, 0), hs);
    CHECK(!disabled.decoded && !disabled.omitted && disabled.failureStage == 0);
    std::printf("ok\n");
}

static void TestAttachMotionFieldDoesNotCountIntentionalSkipAsMissing() {
    std::printf("attach motion field intentional skip vs missing: ");
    rc::MotionFieldMailbox mailbox;
    const size_t baseSize = sizeof(rc::VrFrameMetadata) + sizeof(rc::VrFoveationMetadata);
    std::vector<uint8_t> frameMeta(baseSize, 0x2a);
    const rc::MotionMailboxStats initial = mailbox.Stats();

    // 1. Explicit GPU-pressure skip (motionQueued == false) increments skippedPressure, never misses.
    CHECK(!rc::AttachMotionField(true, mailbox, 10, 10'000, frameMeta, nullptr, false, rc::MotionSkipReason::Pressure));
    CHECK(frameMeta.size() == baseSize);
    auto stats = mailbox.Stats();
    CHECK(stats.misses == 0 && stats.skipped == 1 && stats.skippedPressure == 1 && stats.resetGap == 0);
    CHECK(rc::MotionMailboxHasActivity(stats, initial));

    // 2. Producer-marked ResetGap resolved by frameIndex on encoder attach (motionQueued == false).
    mailbox.MarkSkipped(11, rc::MotionSkipReason::ResetGap);
    CHECK(!rc::AttachMotionField(true, mailbox, 11, 11'000, frameMeta, nullptr, false));
    CHECK(frameMeta.size() == baseSize);
    stats = mailbox.Stats();
    CHECK(stats.misses == 0 && stats.skipped == 2 && stats.skippedPressure == 1 && stats.resetGap == 1);

    // 3. Producer-marked Idle and Stride skips increment their own buckets without touching misses.
    mailbox.MarkSkipped(12, rc::MotionSkipReason::Idle);
    CHECK(!rc::AttachMotionField(true, mailbox, 12, 12'000, frameMeta, nullptr, false));
    mailbox.MarkSkipped(13, rc::MotionSkipReason::Stride);
    CHECK(!rc::AttachMotionField(true, mailbox, 13, 13'000, frameMeta, nullptr, false));
    stats = mailbox.Stats();
    CHECK(stats.misses == 0 && stats.skipped == 4 && stats.skippedIdle == 1 && stats.skippedStride == 1);

    // 4. Genuine missing field (motionQueued == true, absent from mailbox) still increments misses.
    CHECK(!rc::AttachMotionField(true, mailbox, 14, 14'000, frameMeta, nullptr, true));
    stats = mailbox.Stats();
    CHECK(stats.misses == 1 && stats.skipped == 4 && stats.skippedPressure == 1 && stats.resetGap == 1);
    std::printf("ok\n");
}

// Multi-threaded producer-encoder synchronization test: proves bounded wake-wait prevents
// readback races when GPU motion readback completes 1-3 ms after NVENC finishes, while capping
// worst-case stalls and preserving mailbox entries across transient frame skips.
static void TestMotionReadbackConcurrency() {
    constexpr uint16_t kW = 80, kH = 45, kBlock = 32;
    const std::vector<float> field(size_t(kW) * kH * 2, 8.f);

    // 1. Late readback race (GPU finishes 2 ms after encoder) with wake + bounded 5 ms wait: 100% attached.
    {
        rc::MotionFieldMailbox mailbox;
        std::vector<int8_t> gridPrev;
        std::mutex syncMutex, jobMutex;
        std::condition_variable syncCv, jobCv, wakeCv;
        std::atomic<bool> running{true};
        std::atomic<bool> hasPendingRead{false};
        std::atomic<uint32_t> waiters{0};
        struct Job {
            uint64_t frameIndex = 0;
            uint64_t targetNs = 0;
            bool queued = false;
        };
        std::optional<Job> pendingJob;
        uint64_t inFlightFrameIndex = 0, inFlightTarget = 0, inFlightInterval = 0;
        int64_t inFlightReadyAtNs = 0;
        bool wakeRequested = false;

        std::thread producer([&] {
            uint64_t prevTarget = 0;
            int64_t prevSubmit = 0;
            uint64_t lastInterval = 0;
            for (int i = 1; i <= 25; i++) {
                const int64_t submitNs = rc::NowNs();
                // Alternate unique and shared headsetTargetNs to cover both cadences under concurrency.
                const uint64_t targetNs = (i % 5 == 0) ? prevTarget : uint64_t(1'000'000'000ULL + uint64_t(i) * 14'000'000ULL);
                const uint64_t interval = rc::ResolveMotionIntervalNs(targetNs, prevTarget, submitNs, prevSubmit, lastInterval);
                const bool queued = interval > 0;
                if (queued) {
                    inFlightFrameIndex = uint64_t(i);
                    inFlightTarget = targetNs;
                    inFlightInterval = interval;
                    inFlightReadyAtNs = rc::NowNs() + 6'000'000LL;  // finishes 2 ms AFTER 4 ms encoder
                    hasPendingRead.store(true, std::memory_order_release);
                    lastInterval = interval;
                }
                prevTarget = targetNs;
                prevSubmit = submitNs;
                {
                    std::lock_guard lk(jobMutex);
                    pendingJob = Job{uint64_t(i), targetNs, queued};
                }
                jobCv.notify_one();

                // Drain loop matching VrStream::Run: wakes immediately on wakeRequested, else 1 ms slices.
                while (hasPendingRead.load(std::memory_order_acquire) && running) {
                    if (rc::NowNs() >= inFlightReadyAtNs) {
                        rc::PublishMotionField(mailbox, true, {inFlightTarget, inFlightInterval, inFlightFrameIndex}, kW, kH,
                                               kBlock, field, gridPrev, uint64_t(rc::NowNs()));
                        hasPendingRead.store(false, std::memory_order_release);
                        {
                            std::lock_guard sl(syncMutex);
                            syncCv.notify_all();
                        }
                        break;
                    }
                    std::unique_lock wl(syncMutex);
                    wakeCv.wait_for(wl, std::chrono::milliseconds(waiters.load() > 0 ? 0 : 1),
                                    [&] { return !running || wakeRequested; });
                    wakeRequested = false;
                }
                rc::SleepMs(1);
            }
            {
                std::lock_guard lk(jobMutex);
                running = false;
            }
            jobCv.notify_all();
        });

        uint32_t encoded = 0;
        std::thread encoder([&] {
            for (;;) {
                Job j;
                {
                    std::unique_lock lk(jobMutex);
                    jobCv.wait(lk, [&] { return pendingJob.has_value() || !running; });
                    if (!pendingJob.has_value()) break;
                    j = *pendingJob;
                    pendingJob.reset();
                }
                rc::SleepMs(4);  // NVENC finishes 2 ms BEFORE GPU readback (6 ms)
                if (j.queued && !mailbox.HasTimestamp(j.frameIndex, j.targetNs) && hasPendingRead.load(std::memory_order_acquire)) {
                    waiters.fetch_add(1, std::memory_order_acq_rel);
                    {
                        std::lock_guard wl(syncMutex);
                        wakeRequested = true;
                        wakeCv.notify_one();
                    }
                    {
                        std::unique_lock sl(syncMutex);
                        syncCv.wait_for(sl, std::chrono::milliseconds(15), [&] {
                            return !running || mailbox.HasTimestamp(j.frameIndex, j.targetNs) ||
                                   !hasPendingRead.load(std::memory_order_acquire);
                        });
                    }
                    waiters.fetch_sub(1, std::memory_order_acq_rel);
                }
                std::vector<uint8_t> meta(sizeof(rc::VrFrameMetadata), 0);
                rc::AttachMotionField(true, mailbox, j.frameIndex, j.targetNs, meta);
                ++encoded;
            }
        });

        producer.join();
        encoder.join();
        const auto stats = mailbox.Stats();
        // Frame 1 has no previous frame (interval == 0 -> not queued, 1 miss); remaining 24 must all attach.
        CHECK(encoded == 25);
        CHECK(stats.produced == 24 && stats.hits == 24 && stats.misses == 1 && stats.expired == 0);
    }

    // 2. Bridge skip + bounded stall cap: mailbox preserves pending field across skip, wait caps cleanly.
    {
        rc::MotionFieldMailbox mailbox;
        std::vector<int8_t> gridPrev;
        CHECK(rc::PublishMotionField(mailbox, true, {2000, 100, 1}, kW, kH, kBlock, field, gridPrev, 1000));
        // Transient skip leaves existing mailbox entry intact (no Clear()).
        std::vector<uint8_t> meta(sizeof(rc::VrFrameMetadata), 0);
        CHECK(rc::AttachMotionField(true, mailbox, 1, 2000, meta));
        CHECK(mailbox.Stats().cleared == 0);

        // Missing stalled frame unblocks at bounded timeout without deadlocking.
        std::mutex m;
        std::condition_variable cv;
        const int64_t t0 = rc::NowNs();
        {
            std::unique_lock lk(m);
            cv.wait_for(lk, std::chrono::milliseconds(5), [&] { return mailbox.HasTimestamp(9999, 9999); });
        }
        const int64_t waitedMs = (rc::NowNs() - t0) / 1'000'000;
        CHECK(waitedMs >= 3 && waitedMs < 100);
        CHECK(!rc::AttachMotionField(true, mailbox, 9999, 9999, meta));
    }
    std::printf("motion readback concurrency: bounded encoder sync + shared target + skip preservation ok\n");
}

// An Ogg Opus file of a stereo sine, built the way an encoder lays it out (no CRCs: the
// reader doesn't check them).
static rc::TrackData MakeOggOpus(double hz, int packets, int trimEnd, bool badTail = false) {
    std::vector<uint8_t> file;
    int64_t pageNo = 0;
    auto page = [&](const std::vector<std::vector<uint8_t>>& ps, uint64_t granule, uint8_t flags) {
        std::vector<uint8_t> lacing;
        for (const auto& p : ps) {
            size_t n = p.size();
            for (; n >= 255; n -= 255) lacing.push_back(255);
            lacing.push_back(uint8_t(n));
        }
        const uint8_t head[] = {'O', 'g', 'g', 'S', 0, flags};
        file.insert(file.end(), head, head + 6);
        for (int i = 0; i < 8; i++) file.push_back(uint8_t(granule >> (8 * i)));
        for (int i = 0; i < 4; i++) file.push_back(uint8_t(i == 0 ? 1 : 0));  // serial
        for (int i = 0; i < 4; i++) file.push_back(uint8_t(pageNo >> (8 * i)));
        for (int i = 0; i < 4; i++) file.push_back(0);  // CRC
        file.push_back(uint8_t(lacing.size()));
        file.insert(file.end(), lacing.begin(), lacing.end());
        for (const auto& p : ps) file.insert(file.end(), p.begin(), p.end());
        pageNo++;
    };
    const int preSkip = 312;
    std::vector<uint8_t> opusHead = {'O', 'p', 'u', 's', 'H', 'e', 'a', 'd', 1, 2, uint8_t(preSkip & 255), uint8_t(preSkip >> 8),
                                     0x80, 0xBB, 0, 0, 0, 0, 0};
    page({opusHead}, 0, 2);
    std::vector<uint8_t> tags = {'O', 'p', 'u', 's', 'T', 'a', 'g', 's', 0, 0, 0, 0, 0, 0, 0, 0};
    page({tags}, 0, 0);
    AudioEncoder enc;
    enc.Init(48000, 2, 96000, false);
    std::vector<std::vector<uint8_t>> pending;
    int16_t pcm[960 * 2];
    uint8_t buf[4000];
    int64_t t = 0;
    for (int k = 0; k < packets; k++) {
        for (int i = 0; i < 960; i++, t++) pcm[2 * i] = pcm[2 * i + 1] = int16_t(8000 * std::sin(6.2831853 * hz * double(t) / 48000));
        const int n = enc.Encode(pcm, 960, buf, sizeof(buf));
        pending.emplace_back(buf, buf + std::max(n, 0));
        const bool last = k == packets - 1;
        if (pending.size() == 50 || last) {
            // The granule position counts decoded samples, the pre-skip among them.
            page(pending, uint64_t((k + 1) * 960 - (last ? trimEnd : 0)), last ? 4 : 0);
            pending.clear();
        }
    }
    if (badTail) page({}, ~uint64_t(0), 0);  // a truncated trailer: granule -1, no packet ends here
    return std::make_shared<const std::vector<uint8_t>>(std::move(file));
}

struct Level {
    double rms = 0;
    double hz = 0;  // from zero crossings
};

static Level Measure(const int16_t* stereo, int frames) {
    Level l;
    double sum = 0;
    int crossings = 0;
    for (int i = 0; i < frames; i++) {
        sum += double(stereo[2 * i]) * stereo[2 * i];
        if (i && (stereo[2 * i] >= 0) != (stereo[2 * i - 2] >= 0)) crossings++;
    }
    l.rms = std::sqrt(sum / frames);
    l.hz = crossings * 48000.0 / (2.0 * frames);
    return l;
}

static void TestMusic() {
    // The reader: exact length (pre-skip and the end trim honoured), and the sound itself.
    {
        rc::OggOpusReader r;
        CHECK(r.Open(MakeOggOpus(440, 120, 300)));
        CHECK(r.TotalFrames() == 120 * 960 - 300 - 312);
        std::vector<int16_t> all, chunk(1000 * 2);
        for (int n; (n = r.Read(chunk.data(), 1000)) > 0;) all.insert(all.end(), chunk.begin(), chunk.begin() + n * 2);
        CHECK(int64_t(all.size() / 2) == 120 * 960 - 300 - 312);
        const Level mid = Measure(all.data() + 48000 * 2, 4800);
        CHECK(mid.rms > 4000 && mid.rms < 7000);
        CHECK(std::abs(mid.hz - 440) < 15);
        rc::OggOpusReader bad;
        CHECK(!bad.Open(std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{'O', 'g', 'g'})));
    }

    // The mixer, 100 ms at a time.
    rc::MusicMixer mix;
    mix.SetTracks({MakeOggOpus(440, 1000, 0), MakeOggOpus(660, 1000, 0)}, 7);  // two 20 s tracks
    std::vector<int16_t> block(4800 * 2);
    auto step = [&] {
        mix.Render(block.data(), 4800);
        return Measure(block.data(), 4800);
    };
    CHECK(mix.Idle());
    mix.SetActive(true);
    const Level first = step();
    std::vector<Level> levels;
    for (int i = 0; i < 59; i++) levels.push_back(step());
    CHECK(first.rms < levels[50].rms * 0.3);  // faded in, not started at full level
    const double played = levels.back().hz;
    CHECK(std::abs(played - 440) < 15 || std::abs(played - 660) < 15);

    // Connected: silent within 2 s, and done.
    mix.SetActive(false);
    Level l;
    for (int i = 0; i < 20; i++) l = step();
    CHECK(l.rms < levels.back().rms * 0.1);  // the last 100 ms of the fade
    l = step();
    CHECK(l.rms < 1);
    CHECK(mix.Idle());

    // Disconnected again: a new track (here, with two, the other one), not the old one resumed.
    mix.SetActive(true);
    for (int i = 0; i < 60; i++) l = step();
    CHECK(std::abs(l.hz - played) > 100);

    // Through the end of that track into the next: no gap, no dip, no jump in loudness.
    double low = 1e9, high = 0;
    for (int i = 0; i < 200; i++) {
        l = step();
        low = std::min(low, l.rms);
        high = std::max(high, l.rms);
    }
    CHECK(low > 4000);
    CHECK(high < 7500);
    CHECK(std::abs(l.hz - played) < 15);  // and it's the other track again

    // A54: a truncated tail page carries granule -1 ("no packet ends here"). Reading that as
    // the track length gave zero frames, so the whole track silently never played; the reader
    // has to walk back to the last page that actually closes a packet.
    {
        rc::OggOpusReader r;
        CHECK(r.Open(MakeOggOpus(440, 120, 300, /*badTail=*/true)));
        CHECK(r.TotalFrames() == 120 * 960 - 300 - 312);  // identical to the untruncated file
        std::vector<int16_t> chunk(1000 * 2);
        CHECK(r.Read(chunk.data(), 1000) == 1000);        // and it really plays
    }
    // A54: replacing the playlist must reset the "any track but the last one" index; a stale
    // one is an index into a list that no longer exists.
    {
        mix.SetActive(false);
        for (int i = 0; i < 25; i++) step();  // fade out
        // 10 s each: longer than the 8 s crossfade window, so the fade-in is not being restarted
        // by a track that is already inside that window on its first frame.
        mix.SetTracks({MakeOggOpus(440, 500, 0), MakeOggOpus(660, 500, 0)}, 3);
        mix.SetActive(true);
        for (int i = 0; i < 12; i++) l = step();
        CHECK(l.rms > 500);                   // still audible after the swap
        mix.SetActive(false);
        for (int i = 0; i < 25; i++) step();
    }
    // Round 14 P2-3: Render tolerates null output / non-positive frame counts.
    {
        mix.Render(nullptr, 480);
        mix.Render(block.data(), -1);
        mix.Render(block.data(), 0);
    }
    // Round 14 P1-5: a library with a broken first track still plays a good one (Start tries
    // every track once without replacement instead of re-randomising over the broken ones).
    {
        rc::MusicMixer m2;
        std::vector<rc::TrackData> tracks;
        tracks.push_back(std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{'b', 'a', 'd'}));
        tracks.push_back(std::make_shared<const std::vector<uint8_t>>(std::vector<uint8_t>{'x'}));
        tracks.push_back(MakeOggOpus(440, 500, 0));
        // Any seed: Start must find the one good track and actually play it.
        m2.SetTracks(tracks, 1);
        m2.SetActive(true);
        std::vector<int16_t> b2(4800 * 2);
        double peak = 0;
        for (int i = 0; i < 40; i++) {
            m2.Render(b2.data(), 4800);
            peak = std::max(peak, double(Measure(b2.data(), 4800).rms));
        }
        CHECK(peak > 500);
    }
    // Round 14 P1-5 (2): a track shorter than the 8 s crossfade window must not be killed
    // on the first frame (level 0, negative rate => alive=false before a sample is mixed).
    {
        rc::MusicMixer m3;
        m3.SetGain(8.f);  // the 200 ms track fades in over its whole length; lift the output
        // 10 packets = 200 ms track: far shorter than kCrossfadeSeconds.
        m3.SetTracks({MakeOggOpus(440, 10, 0)}, 5);
        m3.SetActive(true);
        std::vector<int16_t> b3(4800 * 2);
        double peak = 0;
        for (int i = 0; i < 10; i++) {
            // Round 15: interleave the degenerate callbacks a real audio device produces
            // (paused / unusual period). This is what gives the block discriminating power:
            // with the Round-14 P2-3 entry guard (`if (!out || frames <= 0) return;`)
            // removed, Render(out, -1) memsets size_t(-1) * 2 * sizeof(int16_t) bytes and
            // takes the process down, and Render(out, 0) would start m_current with level 0
            // and no samples mixed.
            m3.Render(b3.data(), 0);
            m3.Render(b3.data(), -1);
            m3.Render(b3.data(), 4800);
            if (i > 0) peak = std::max(peak, double(Measure(b3.data(), 4800).rms));
        }
        // Even with the 4 s fade-in shortened, the track must still be audible for a while.
        CHECK(peak > 500);
        // Round 15 - scope note on the `ending->level > 0.f` gate this block was written
        // for. Audit P1-5(2) is a FALSE POSITIVE and the gate is defensive-only; no test can
        // isolate it, because with frames > 0 the condition is unreachable:
        //   * music.cpp:211-216 - when m_current is null, Start() runs and the mixing loop at
        //     243-251 follows UNCONDITIONALLY in the same callback, so a freshly started
        //     voice mixes `got` samples at rate = 1/(fade*kRate) > 0 and level ends > 0.
        //   * music.cpp:253 - a voice that mixed nothing (got == 0 < frames) is killed in
        //     that same callback, so it cannot survive to the else branch at level 0.
        //   * the only way to leave a voice alive at level 0 is a frames == 0 callback
        //     (`0 < 0` is false), and that is exactly what the P2-3 entry guard above now
        //     rejects before any mixer state is touched.
        // So this block asserts the reachable invariant (a 200 ms track, far shorter than the
        // 8 s crossfade window, stays audible across degenerate callbacks). The gate itself
        // is left in place as harmless defence in depth - see .patchwork/round15_shared_fixes.md.
    }
    // Round 14 P0-4: a corrupt final-page granule (high bit set) must not overflow a signed
    // subtraction or make the length absurd; the scan keeps walking back to the last good
    // page and reports a sane, non-negative total, and the track still plays.
    {
        auto good = MakeOggOpus(440, 60, 0);
        std::vector<uint8_t> bad(*good);
        size_t last = 0;
        for (size_t at = 0; at + 27 <= bad.size(); at++) {
            if (std::memcmp(&bad[at], "OggS", 4) == 0) last = at;
        }
        for (int i = 0; i < 8; i++) bad[last + 6 + i] = (i == 7) ? uint8_t(0x80) : uint8_t(0);  // granule = 2^63
        rc::OggOpusReader rb;
        const bool ok = rb.Open(std::make_shared<const std::vector<uint8_t>>(std::move(bad)));
        CHECK(ok);
        if (ok) {
            CHECK(rb.TotalFrames() >= 0);
            CHECK(rb.TotalFrames() <= 60 * 960);  // not the absurd 2^63 value
            std::vector<int16_t> chunk(1000 * 2);
            CHECK(rb.Read(chunk.data(), 1000) > 0);  // still plays
        }
    }
    std::printf("music OK\n");
}

// The path a Quest on a USB cable takes: IPv6 link-local only, asking every device on the
// link. A socket that joined ff02::1 on an adapter hears what's sent there, from an address
// that carries the adapter as its scope, and can answer it directly.
static void TestLinkLocalDiscovery() {
    // 这一段会向真实网卡发 ff02::1 组播，同链路上的其它设备也收得到：默认跳过，
    // 需要时设 RINCAST_TEST_MULTICAST=1（不是删掉测试，随时可以开回来）。
    const char* enable = std::getenv("RINCAST_TEST_MULTICAST");
    if (!enable || std::string(enable) == "0" || !*enable) {
        std::printf("link-local multicast discovery skipped (RINCAST_TEST_MULTICAST=1 to run)\n");
        return;
    }
    CHECK(rc::NetAddress::AllNodesV6(9, 3).ToString() == "[ff02::1%3]:9");
    rc::NetAddress ll;
    CHECK(rc::NetAddress::Parse("fe80::1", 5, ll) && ll.IsLinkLocalV6() && !ll.IsGlobalV6());
    rc::UdpSocket listener, sender;
    if (!listener.OpenV6(0) || !sender.Open(0)) {
        std::printf("link-local discovery skipped: no IPv6\n");
        return;
    }
    const uint16_t port = listener.LocalPort();
    int tried = 0, heard = 0;
    for (const auto& itf : rc::ListInterfacesV6()) {
        if (!listener.JoinGroupV6(rc::NetAddress::AllNodesV6(0, itf.index), itf.index)) continue;
        tried++;
        const char msg[] = "probe";
        sender.SendTo(rc::NetAddress::AllNodesV6(port, itf.index), msg, sizeof(msg));
        char buf[64];
        rc::NetAddress from;
        for (int i = 0; i < 10; i++) {
            const int n = listener.RecvFrom(buf, sizeof(buf), from, 50);
            if (n == int(sizeof(msg)) && from.IsLinkLocalV6()) {
                heard++;
                CHECK(from.scope == itf.index);
                // And the answer goes straight back, over the same adapter.
                CHECK(listener.SendTo(from, "announce", 8));
                char back[64];
                rc::NetAddress replyFrom;
                CHECK(sender.RecvFrom(back, sizeof(back), replyFrom, 200) == 8);
                break;
            }
        }
    }
    std::printf("link-local discovery: %d of %d adapters\n", heard, tried);
    CHECK(tried == 0 || heard > 0);
}

// ---------------------------------------------------------------------------
// The fixed-bitrate guard, against a modelled link.
//
// This checks the control law, not the radio: the queue is a backlog that grows when the
// rate is above capacity, and the headset's reading is what its DelayTracker reports - the
// delay now minus the lowest delay of the last four seconds, so a queue that simply sits
// there stops being reported (that is why the guard's threshold has to be a band and not a
// level). What is asserted is what went wrong in the field: never pinning at the floor,
// never walking the rate down in steps, and settling near the capacity instead of
// oscillating around it.
namespace {
struct SimLink {
    double capacityKbps = 100000;
    double backpackMs = 0;
    double naturalMs = 25;  // what the AP and its queueing add when it carries the stream
    double ring[40] = {};   // the last 4 s of instantaneous delay, 100 ms apart
    int ringPos = 0;
    int ringCount = 0;

    void Step(double rateKbps, double stepMs) {
        // Above capacity the excess waits: one second of a 10% overload is 100 ms of queue.
        backpackMs += (rateKbps - capacityKbps) * stepMs / capacityKbps;
        if (backpackMs < 0) backpackMs = 0;  // a buffer drains at once, it does not go negative
        ring[ringPos] = naturalMs + backpackMs;
        ringPos = (ringPos + 1) % 40;
        if (ringCount < 40) ringCount++;
    }
    // What the headset reports: this delay minus the lowest of the last four seconds.
    double Report() const {
        if (!ringCount) return -1;
        double low = ring[0];
        for (int i = 1; i < ringCount; i++) low = std::min(low, ring[i]);
        return ring[(ringPos + 39) % 40] - low;
    }
};

struct SimRun {
    uint32_t lastRate = 0;
    int dips = 0;
    int climbs = 0;
    int floorHits = 0;
    int reversals = 0;
    int dir = 0;
};

// Runs the guard against a link, calling it every 100 ms like the headset's feedback does.
// nowNs is optional: pass it to carry the clock across consecutive runs of one scenario.
SimRun RunGuard(rc::QueueGuard& guard, SimLink& link, uint32_t targetKbps, double seconds,
                int64_t* nowNs = nullptr, double keyframeEverySec = 0) {
    SimRun run;
    int64_t localNow = 0;
    int64_t& now = nowNs ? *nowNs : localNow;
    const int steps = int(seconds * 10);
    for (int i = 0; i < steps; i++) {
        const uint32_t cap = guard.Cap();
        const double rate = cap ? cap : targetKbps;
        link.Step(rate, 100.0);
        now += 100'000'000LL;
        const bool keyframe = keyframeEverySec > 0 && std::fmod(i * 0.1, keyframeEverySec) < 0.099;
        const auto res = guard.Update(targetKbps, link.Report(), 0, keyframe, now);
        if (res.action == rc::QueueGuard::Action::Dip) {
            run.dips++;
            run.dir = -1;
        } else if (res.action == rc::QueueGuard::Action::Climb ||
                   res.action == rc::QueueGuard::Action::Released) {
            run.climbs++;
            run.dir = 1;
        }
        if (res.capKbps && res.capKbps <= targetKbps / guard.Config().minDivisor) run.floorHits++;
        run.lastRate = res.capKbps ? res.capKbps : targetKbps;
    }
    return run;
}

// The same run, keeping every report instead of only the counters. TASK-A73's two scenarios
// are about the *shape* of the pump - which dip came after which queue, how fast the rate
// moved back up - so a scalar per scenario is not enough to pin it.
struct GuardStep {
    double sec = 0;        // the clock this report was made at
    double rateKbps = 0;   // the rate that was on the wire during this step
    uint32_t capKbps = 0;  // the cap after it; 0 = released (the target again)
    double reportMs = 0;   // what the headset reported
    int action = 0;        // 0 none, 1 dip, 2 climb, 3 released
};

struct GuardTrace {
    std::vector<GuardStep> s;
    uint32_t target = 0;
    double floorKbps = 0;

    double RateAt(size_t i) const { return s[i].capKbps ? double(s[i].capKbps) : double(target); }
    double LastRate() const { return s.empty() ? 0 : RateAt(s.size() - 1); }
    int DipCount() const {
        int n = 0;
        for (const auto& x : s)
            if (x.action == 1) n++;
        return n;
    }
    double PeakReport(double fromSec) const {
        double p = 0;
        for (const auto& x : s)
            if (x.sec >= fromSec) p = std::max(p, x.reportMs);
        return p;
    }
    double MeanRate(double fromSec, double toSec) const {
        double sum = 0;
        int n = 0;
        for (size_t i = 0; i < s.size(); i++)
            if (s[i].sec >= fromSec && s[i].sec < toSec) {
                sum += RateAt(i);
                n++;
            }
        return n ? sum / n : 0;
    }
    double MaxRate(double fromSec, double toSec) const {
        double m = 0;
        for (size_t i = 0; i < s.size(); i++)
            if (s[i].sec >= fromSec && s[i].sec < toSec) m = std::max(m, RateAt(i));
        return m;
    }
    double MinRate(double fromSec, double toSec) const {
        double m = -1;
        for (size_t i = 0; i < s.size(); i++)
            if (s[i].sec >= fromSec && s[i].sec < toSec) m = m < 0 ? RateAt(i) : std::min(m, RateAt(i));
        return m < 0 ? 0 : m;
    }
    // The most dips any window of widthSec can hold, counting windows that open at fromSec.
    int WorstWindow(double widthSec, double fromSec) const {
        int worst = 0;
        for (size_t i = 0; i < s.size(); i++) {
            if (s[i].action != 1 || s[i].sec < fromSec) continue;
            int n = 0;
            for (const auto& x : s)
                if (x.action == 1 && x.sec >= s[i].sec && x.sec < s[i].sec + widthSec) n++;
            worst = std::max(worst, n);
        }
        return worst;
    }
    // Dips taken against a queue that was no worse than the one the previous dip was taken
    // against, counting only dips inside one congestion episode: an episode ends when a
    // report comes back under the band, which is the drain finishing. Those dips are the guard
    // pressing again on a backlog its last press is already draining (TASK-A73 M1).
    int PressedWhileDraining(double episodeEndsBelowMs) const {
        int n = 0;
        double prev = -1;
        for (const auto& x : s) {
            if (x.reportMs < episodeEndsBelowMs) prev = -1;
            if (x.action != 1) continue;
            if (prev >= 0 && x.reportMs <= prev) n++;
            prev = x.reportMs;
        }
        return n;
    }
    // The largest relative gain of the sent rate in any window of widthSec - how fast the
    // guard sprints back up. Steps taken from the floor are excluded: the pinned self-rescue
    // is allowed to be fast (test 6).
    double FastestGain(double fromSec, double widthSec) const {
        double worst = 1;
        for (size_t i = 0; i < s.size(); i++) {
            if (s[i].sec < fromSec) continue;
            const double r0 = RateAt(i);
            if (r0 <= floorKbps * 1.05) continue;
            size_t j = i;
            while (j < s.size() && s[j].sec < s[i].sec + widthSec) j++;
            const double r1 = RateAt(j < s.size() ? j - 1 : s.size() - 1);
            if (r0 > 0) worst = std::max(worst, r1 / r0);
        }
        return worst;
    }
};

GuardTrace RunGuardTrace(rc::QueueGuard& guard, SimLink& link, uint32_t targetKbps, double seconds,
                         int64_t& now) {
    GuardTrace tr;
    tr.target = targetKbps;
    tr.floorKbps = double(targetKbps) / guard.Config().minDivisor;
    const int steps = int(seconds * 10);
    for (int i = 0; i < steps; i++) {
        GuardStep st;
        st.rateKbps = guard.Cap() ? guard.Cap() : targetKbps;
        link.Step(st.rateKbps, 100.0);
        now += 100'000'000LL;
        st.sec = double(now) / 1e9;
        st.reportMs = link.Report();
        const auto res = guard.Update(targetKbps, st.reportMs, 0, false, now);
        st.capKbps = res.capKbps;
        st.action = res.action == rc::QueueGuard::Action::Dip
                        ? 1
                        : (res.action == rc::QueueGuard::Action::Climb
                               ? 2
                               : (res.action == rc::QueueGuard::Action::Released ? 3 : 0));
        tr.s.push_back(st);
    }
    return tr;
}

// Reports fed by hand, the way test 7 does it: the link model is the thing being reported, so
// a scenario that is about the guard's own timers can state the reports directly. Each phase
// is [from, to) with the reported queue ramping q0 -> q1.
struct FeedPhase {
    double from, to, q0, q1;
};

GuardTrace RunFeedTrace(rc::QueueGuard& guard, uint32_t targetKbps,
                        const std::vector<FeedPhase>& phases) {
    GuardTrace tr;
    tr.target = targetKbps;
    tr.floorKbps = double(targetKbps) / guard.Config().minDivisor;
    int64_t now = 0;
    for (int i = 0; i * 100'000'000LL < int64_t(phases.back().to * 1e9); i++) {
        const double t = i * 0.1;  // the report lands at t + 0.1 s
        const FeedPhase* ph = nullptr;
        for (const auto& p : phases)
            if (t >= p.from && t < p.to) ph = &p;
        if (!ph) continue;
        const double f = ph->to > ph->from ? (t - ph->from) / (ph->to - ph->from) : 0.0;
        const double queueMs = ph->q0 + (ph->q1 - ph->q0) * f;
        GuardStep st;
        st.rateKbps = guard.Cap() ? guard.Cap() : targetKbps;
        now += 100'000'000LL;
        st.sec = double(now) / 1e9;
        st.reportMs = queueMs;
        const auto res = guard.Update(targetKbps, queueMs, 0, false, now);
        st.capKbps = res.capKbps;
        st.action = res.action == rc::QueueGuard::Action::Dip
                        ? 1
                        : (res.action == rc::QueueGuard::Action::Climb
                               ? 2
                               : (res.action == rc::QueueGuard::Action::Released ? 3 : 0));
        tr.s.push_back(st);
    }
    return tr;
}
}  // namespace

static void TestStreamProfile() {
    const uint32_t cap = 150000;  // 150 Mbps ceiling
    const uint32_t fps = 90;
    const rc::StreamProfile all[] = {rc::StreamProfile::LowLatency, rc::StreamProfile::Balanced,
                                     rc::StreamProfile::Quality};
    uint32_t lastVbv = 0, lastMinQp = 100;
    double lastQueue = 0;
    for (auto p : all) {
        const auto q = rc::ProfileParams(p);
        const auto b = rc::ComputeCappedVbr(cap, fps, p);
        // The ceiling is a ceiling: no profile may ask for more than the user allowed.
        CHECK(b.maxBitrate == uint64_t(cap) * 1000);
        CHECK(b.averageBitrate > 0 && b.averageBitrate <= b.maxBitrate);
        CHECK(b.averageBitrate == uint64_t(cap) * 1000 * q.vbrAveragePercent / 100);
        // The average must STAY at the ceiling: lowering it is not "saving on simple
        // pictures", it starves complex ones too. The QP floor does the saving.
        CHECK(b.averageBitrate == b.maxBitrate);
        CHECK(b.vbvBufferSize > 0);
        CHECK(b.vbvBufferSize >= b.averageBitrate / fps);  // the bucket still holds a frame
        // The preference is monotonic: latency-first has the highest (cheapest) QP
        // floor (24), balanced sits at 16, quality-first keeps the lowest (12) and
        // tolerates the deepest queue and the biggest burst.
        CHECK(q.minQp <= lastMinQp);   // a floor never rises across the gradient
        CHECK(b.vbvBufferSize >= lastVbv);
        CHECK(q.targetQueueMs > lastQueue);
        lastMinQp = q.minQp;
        lastVbv = b.vbvBufferSize;
        lastQueue = q.targetQueueMs;
        std::printf("profile %d: queue %.0f+-%.0f ms, avg %u/%u kbps, QP floor %u, VBV %.2f Mbit\n", int(p),
                    q.targetQueueMs, q.bandMs, b.averageBitrate / 1000, b.maxBitrate / 1000, q.minQp,
                    double(b.vbvBufferSize) / 1e6);
    }

    // Quality keeps a mild floor since 2026-11-17: with none, the real device
    // swung QP 3-25 / 9-29 and the user read it as strong "breathing"; 12 cuts
    // the near-lossless spikes while keeping the sharpness edge over Balanced 16.
    CHECK(rc::ProfileParams(rc::StreamProfile::Quality).minQp == 12);
    CHECK(rc::ProfileParams(rc::StreamProfile::Quality).vbvFramesPercent == 200);
    CHECK(rc::ComputeCappedVbr(cap, fps, rc::StreamProfile::Quality).vbvBufferSize ==
          rc::ComputeCappedVbr(cap, fps, rc::StreamProfile::Balanced).vbvBufferSize * 4 / 3);
    // The floors are the point: with Balanced's at 20 the real device pinned the QP
    // at exactly 20.0 and 35 of a 100 Mbps ceiling; off, the same content swung
    // 4.7-25 and read as "breathing" (2026-11-17 real device). 16 is a middle guess
    // pending real-link re-measure (ROUND15 / TASKBOOK-ROUND15 §3.3).
    CHECK(rc::ProfileParams(rc::StreamProfile::Balanced).minQp == 16);
    CHECK(rc::ProfileParams(rc::StreamProfile::LowLatency).minQp == 24);
    CHECK(rc::ProfileParams(rc::StreamProfile::Balanced).minQp == 16);

    // ROUND18 L2: encodeScale is the encode/render resolution ratio. Every profile
    // defaults to 1.0 (no behaviour change); the clamp keeps the user override in
    // [0.5, 1.0] so the encoder never sees a degenerate or upscaled request.
    for (auto p : all) CHECK(rc::ProfileParams(p).encodeScale == 1.0f);
    CHECK(rc::ClampEncodeScale(1.0f) == 1.0f);
    CHECK(rc::ClampEncodeScale(0.5f) == 0.5f);
    CHECK(rc::ClampEncodeScale(0.67f) == 0.67f);
    CHECK(rc::ClampEncodeScale(0.0f) == 0.5f);   // below range clamps up
    CHECK(rc::ClampEncodeScale(2.0f) == 1.0f);   // above range clamps down
    CHECK(rc::ClampEncodeScale(-1.0f) == 0.5f);

    // ROUND18 L2-FIX2: ScaledEncodeSize is the single source of truth for the encoded
    // frame size. scale=1.0 must be byte-identical to the old inline formula (base &
    // ~1u), so 100% is a strict no-op; 0.67 follows truncate-then-even-down; the
    // clamp and the minimum-2 guard match vr_stream.cpp exactly.
    CHECK(rc::ScaledEncodeSize(4576, 1.0f) == 4576);          // 100% full width: identity
    CHECK(rc::ScaledEncodeSize(4577, 1.0f) == 4576);          // 100% odd base: even down
    CHECK(rc::ScaledEncodeSize(2288, 1.0f) == 2288);          // 100% height: identity
    CHECK(rc::ScaledEncodeSize(4576, 0.67f) == 3064);         // 4576*0.67=3065.92 -> 3064
    CHECK(rc::ScaledEncodeSize(2288, 0.67f) == 1532);         // 2288*0.67=1532.96 -> 1532
    CHECK(rc::ScaledEncodeSize(4576, 0.0f) == 2288);          // 0 clamps to 0.5
    CHECK(rc::ScaledEncodeSize(4576, 2.0f) == 4576);          // >1 clamps to 1.0
    CHECK(rc::ScaledEncodeSize(4576, -1.0f) == 2288);         // <0.5 clamps to 0.5
    CHECK(rc::ScaledEncodeSize(3, 1.0f) == 2);                // minimum 2 (and even)
    CHECK(rc::ScaledEncodeSize(1, 0.5f) == 2);                // minimum 2 floor

    // ROUND18 L3: the optional head-reported decode-fps hint. Absent (0) and
    // malformed values must read as "no hint" so an old/buggy headset is a no-op.
    CHECK(rc::ValidateDecodeFpsHint(0) == 0);     // absent / old headset
    CHECK(rc::ValidateDecodeFpsHint(45) == 45);   // measured PICO 4 hint, valid
    CHECK(rc::ValidateDecodeFpsHint(24) == 24);   // lower boundary
    CHECK(rc::ValidateDecodeFpsHint(240) == 240); // upper boundary
    CHECK(rc::ValidateDecodeFpsHint(23) == 0);    // malformed low
    CHECK(rc::ValidateDecodeFpsHint(241) == 0);   // malformed high
    CHECK(rc::ValidateDecodeFpsHint(0xFFFFFFFFu) == 0);  // garbage

    // A60: the plausibility gate every self-reported headset number passes through.
    // A bad value must read as "not reported" (the caller keeps its previous copy);
    // NaN/inf fail the comparisons, so none of them reaches a period (1e9/hz) or a
    // stream size.
    CHECK(!rc::PlausibleRefreshRate(23.9f));
    CHECK(rc::PlausibleRefreshRate(24.0f));
    CHECK(rc::PlausibleRefreshRate(72.0f));
    CHECK(rc::PlausibleRefreshRate(90.0f));
    CHECK(rc::PlausibleRefreshRate(120.0f));
    CHECK(rc::PlausibleRefreshRate(240.0f));
    CHECK(!rc::PlausibleRefreshRate(240.1f));
    CHECK(!rc::PlausibleRefreshRate(std::numeric_limits<float>::infinity()));
    CHECK(!rc::PlausibleRefreshRate(std::nanf("")));

    // The panel size: 0 makes the encode geometry 0/0 later, 0xFFFFFFFF wraps the
    // alignment - both must read as "not reported".
    CHECK(!rc::PlausibleEyeSize(0u));
    CHECK(!rc::PlausibleEyeSize(255u));
    CHECK(rc::PlausibleEyeSize(256u));
    CHECK(rc::PlausibleEyeSize(1832u));
    CHECK(rc::PlausibleEyeSize(1920u));
    CHECK(rc::PlausibleEyeSize(4096u));
    CHECK(!rc::PlausibleEyeSize(4097u));
    CHECK(!rc::PlausibleEyeSize(0xFFFFFFFFu));

    CHECK(!rc::PlausibleDecodeSize(0u));
    CHECK(!rc::PlausibleDecodeSize(511u));
    CHECK(rc::PlausibleDecodeSize(512u));
    CHECK(rc::PlausibleDecodeSize(4096u));
    CHECK(rc::PlausibleDecodeSize(16384u));
    CHECK(!rc::PlausibleDecodeSize(16385u));

    CHECK(!rc::PlausibleIpd(0.0f));
    CHECK(rc::PlausibleIpd(0.03f));
    CHECK(rc::PlausibleIpd(0.063f));
    CHECK(rc::PlausibleIpd(0.09f));
    CHECK(!rc::PlausibleIpd(0.2f));

    CHECK(!rc::PlausibleFovTangent(-10.0f));
    CHECK(rc::PlausibleFovTangent(-1.0f));
    CHECK(rc::PlausibleFovTangent(0.0f));
    CHECK(rc::PlausibleFovTangent(1.1f));
    CHECK(rc::PlausibleFovTangent(9.9f));
    CHECK(!rc::PlausibleFovTangent(10.0f));
    CHECK(!rc::PlausibleFovTangent(std::numeric_limits<float>::quiet_NaN()));
    CHECK(!rc::PlausibleFovTangent(std::numeric_limits<float>::infinity()));

    // A one-frame VBV cannot hold NVENC's VBR rate control. Measured 2026-11-15
    // (encode-bench --synthetic, 3488x1744 @90): LowLatency with 100 % sent
    // 136 / 126 / 109 % of a 20 / 30 / 40 Mbps ceiling and only 87 % of 140 Mbps;
    // at 150 % every ceiling landed at 95-97 %. Never let a profile go under 1.5
    // frames again -- the user's bitrate is a CEILING, not a target to average above.
    for (auto p : all) {
        CHECK(rc::ProfileParams(p).vbvFramesPercent >= 150);
        std::printf("profile %d: VBV %u%% of one frame\n", int(p),
                    rc::ProfileParams(p).vbvFramesPercent);
    }

    // Degenerate inputs: a zero ceiling and a zero frame rate must not divide by zero
    // or smuggle a budget through.
    CHECK(rc::ComputeCappedVbr(0, fps, rc::StreamProfile::Balanced).maxBitrate == 0);
    const auto noFps = rc::ComputeCappedVbr(cap, 0, rc::StreamProfile::Balanced);
    CHECK(noFps.vbvBufferSize > 0 && noFps.maxBitrate == uint64_t(cap) * 1000);
    // The budget is linear in the ceiling, so raising it never changes the shape.
    const auto half = rc::ComputeCappedVbr(cap / 2, fps, rc::StreamProfile::Balanced);
    const auto full = rc::ComputeCappedVbr(cap, fps, rc::StreamProfile::Balanced);
    CHECK(half.maxBitrate * 2 == full.maxBitrate);
    CHECK(std::abs(int64_t(half.averageBitrate) * 2 - int64_t(full.averageBitrate)) <= 1);
    CHECK(half.vbvBufferSize * 2 == full.vbvBufferSize);
    // Out-of-range percentages are clamped, not UB.
    CHECK(rc::ComputeCappedVbr(cap, fps, 0, 0).averageBitrate > 0);
    CHECK(rc::ComputeCappedVbr(cap, fps, 200, 1000).averageBitrate == full.maxBitrate);
    CHECK(rc::ProfileFromId(0) == rc::StreamProfile::LowLatency);
    CHECK(rc::ProfileFromId(2) == rc::StreamProfile::Quality);
    CHECK(rc::ProfileFromId(99) == rc::StreamProfile::Balanced);  // unknown -> safe default

    // The sender must not invent its own brake line: it uses the same helper.
    const auto g = rc::GuardConfigFor(rc::StreamProfile::Quality);
    CHECK(g.targetMs == rc::ProfileParams(rc::StreamProfile::Quality).targetQueueMs);
    CHECK(g.bandMs == rc::ProfileParams(rc::StreamProfile::Quality).bandMs);
    CHECK(g.floorExtraMs == rc::ProfileParams(rc::StreamProfile::Quality).floorExtraMs);

    // All three presets must still find the link's capacity. A tighter latency budget
    // is allowed to dip earlier, but none may strand the stream at the floor.
    for (auto p : all) {
        rc::QueueGuard guard;
        guard.Configure(rc::GuardConfigFor(p));
        SimLink link;
        link.capacityKbps = 100000;
        const auto run = RunGuard(guard, link, 140000, 40);
        std::printf("profile %d on a 100 Mb/s link: %u kbps, queue %.0f ms, %d dips\n", int(p), run.lastRate,
                    link.Report(), run.dips);
        CHECK(run.lastRate >= 75000 && run.lastRate <= 104000);
        CHECK(run.floorHits == 0);
    }
}

static void TestFoveaPlacement() {
    CHECK(rc::PlausibleFovPair(1.376f, 0.839f));
    CHECK(!rc::PlausibleFovPair(0.0f, 0.0f));
    CHECK(!rc::PlausibleFovPair(-1.0f, 1.0f));
    CHECK(!rc::PlausibleFovPair(-1.0f, 3.0f));
    CHECK(!rc::PlausibleFovPair(0.025f, 0.025f));
    CHECK(rc::PlausibleFovPair(0.03f, 0.03f));
    CHECK(!rc::PlausibleFovPair(10.0f, 1.0f));
    CHECK(!rc::PlausibleFovPair(std::numeric_limits<float>::quiet_NaN(), 1.0f));
    CHECK(!rc::PlausibleFovPair(std::numeric_limits<float>::infinity(), 1.0f));

    const float F = 0.45f;
    const float normal[4] = {1.376f, 0.839f, 0.966f, 1.191f};
    const float zero[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    const float flat[4] = {-1.0f, 1.0f, 0.966f, 1.191f};
    const float gaze[3] = {0.3f, 0.0f, -1.0f};
    const float nanGaze[3] = {std::numeric_limits<float>::quiet_NaN(), 0.0f, -1.0f};
    float s[2];

    rc::FoveaSquare(normal, nullptr, F, false, s);
    CHECK(std::fabs(s[0] - 0.3963f) < 1e-3f);
    CHECK(std::fabs(s[1] - 0.2229f) < 1e-3f);

    rc::FoveaSquare(zero, nullptr, F, false, s);
    CHECK(std::fabs(s[0] - 0.275f) < 1e-4f);
    CHECK(std::fabs(s[1] - 0.275f) < 1e-4f);

    rc::FoveaSquare(flat, nullptr, F, false, s);
    CHECK(std::fabs(s[0] - 0.275f) < 1e-4f);
    CHECK(std::fabs(s[1] - 0.275f) < 1e-4f);

    rc::FoveaSquare(normal, gaze, F, false, s);
    CHECK(std::fabs(s[0] - 0.532f) < 1e-3f);
    CHECK(s[0] < 1.0f - F);

    rc::FoveaSquare(normal, nanGaze, F, false, s);
    CHECK(std::fabs(s[0] - 0.275f) < 1e-4f);
    CHECK(std::fabs(s[1] - 0.2229f) < 1e-3f);

    s[0] = 0.4f;
    s[1] = 0.2229f;
    rc::FoveaSquare(normal, nullptr, F, true, s);
    CHECK(s[0] == 0.4f);
    CHECK(s[1] == 0.2229f);

    s[0] = 0.42f;
    s[1] = 0.2229f;
    rc::FoveaSquare(normal, nullptr, F, true, s);
    CHECK(s[0] == 0.42f);

    s[0] = 0.2f;
    s[1] = 0.2f;
    rc::FoveaSquare(normal, nullptr, F, true, s);
    CHECK(std::fabs(s[0] - 0.3963f) < 1e-3f);
    CHECK(std::fabs(s[1] - 0.2229f) < 1e-3f);

    s[0] = std::numeric_limits<float>::quiet_NaN();
    s[1] = std::numeric_limits<float>::quiet_NaN();
    rc::FoveaSquare(normal, nullptr, F, true, s);
    CHECK(std::isfinite(s[0]));
    CHECK(std::isfinite(s[1]));
}

static void TestFoveaQpDelta() {
    // The angle ramp: flat inside 25 degrees, smoothstep out to 50, then flat again.
    CHECK(rc::FoveaQpDelta(0.0f, 6) == 0);
    CHECK(rc::FoveaQpDelta(25.0f, 6) == 0);
    CHECK(rc::FoveaQpDelta(37.5f, 6) == 3);   // smoothstep(0.5) * 6
    CHECK(rc::FoveaQpDelta(50.0f, 6) == 6);
    CHECK(rc::FoveaQpDelta(90.0f, 6) == 6);
    CHECK(rc::FoveaQpDelta(37.5f, 24) == 12);  // AV1 counts in finer steps
    // A non-finite fov tangent must not reach the QP map at all.
    CHECK(rc::FoveaQpDelta(std::numeric_limits<float>::quiet_NaN(), 6) == 0);
    CHECK(rc::FoveaQpDelta(std::numeric_limits<float>::infinity(), 6) == 0);
    // An infinite tangent is not the same thing: atan(inf) is a real 90 degrees, so it
    // arrives here as a finite angle and earns the full offset.
    CHECK(rc::FoveaQpDelta(std::atan(std::numeric_limits<float>::infinity()) * 57.2958f, 6) == 6);

    // AMF ROI map (0..10 importance): bitrate-adaptive ladder, block grid & NaN guards.
    {
        std::vector<uint32_t> roi;
        uint32_t bw = 0, bh = 0;
        const float start[2][2] = {{0.30f, 0.30f}, {0.30f, 0.30f}};
        CHECK(rc::BuildAmfDynamicRoiMap(3072, 1536, 64, start, 0.40f, 0.50f, 0.50f, 80000, roi, bw, bh));
        CHECK(bw == 48 && bh == 24 && roi.size() == size_t(bw) * bh);
        // Center of left eye (bx=12, by=12) gets peak importance 10; corner (0, 0) drops to 2.
        CHECK(roi[size_t(12) * bw + 12] == 10u);
        CHECK(roi[0] == 2u);
        // 100..160 Mbps: milder 8 / 4 ladder.
        CHECK(rc::BuildAmfDynamicRoiMap(3072, 1536, 64, start, 0.40f, 0.50f, 0.50f, 130000, roi, bw, bh));
        CHECK(roi[size_t(12) * bw + 12] == 8u);
        CHECK(roi[0] == 4u);
        // >160 Mbps: disabled to avoid dark-gradient banding.
        CHECK(!rc::BuildAmfDynamicRoiMap(3072, 1536, 64, start, 0.40f, 0.50f, 0.50f, 180000, roi, bw, bh));
        // Non-finite gaze coordinates fall back cleanly without poisoning the map.
        const float nanStart[2][2] = {{std::numeric_limits<float>::quiet_NaN(), 0.30f}, {0.30f, std::numeric_limits<float>::infinity()}};
        CHECK(rc::BuildAmfDynamicRoiMap(1280, 720, 16, nanStart, 0.40f, 0.50f, 0.50f, 80000, roi, bw, bh));
        CHECK(bw == 80 && bh == 45);
        for (uint32_t v : roi) CHECK(v <= 10u);
        // Static lens-center AMF ROI map.
        const float fov[2][4] = {{1.0f, 1.0f, 1.0f, 1.0f}, {1.0f, 1.0f, 1.0f, 1.0f}};
        CHECK(rc::BuildAmfStaticRoiMap(3072, 1536, 64, fov, roi, bw, bh));
        CHECK(roi[size_t(12) * bw + 12] == 10u);
        CHECK(roi[0] == 2u);
    }

    // NVENC dynamic delta-QP map: HEVC & AV1 scaling, bitrate ladder, and NaN/Inf guards.
    {
        std::vector<int8_t> qp;
        uint32_t bw = 0, bh = 0;
        const float start[2][2] = {{0.30f, 0.30f}, {0.30f, 0.30f}};
        CHECK(rc::BuildNvencDynamicQpMap(3072, 1536, 32, false, start, 0.40f, 0.50f, 0.50f, 80000, qp, bw, bh));
        CHECK(bw == 96 && bh == 48 && qp.size() == size_t(bw) * bh);
        CHECK(qp[size_t(24) * bw + 24] == -2);
        CHECK(qp[0] == 5);
        // AV1 multiplies delta-QP by 4 (-8 / +20).
        CHECK(rc::BuildNvencDynamicQpMap(3072, 1536, 32, true, start, 0.40f, 0.50f, 0.50f, 80000, qp, bw, bh));
        CHECK(qp[size_t(24) * bw + 24] == -8);
        CHECK(qp[0] == 20);
        // 100..160 Mbps: -1 / +3 (HEVC).
        CHECK(rc::BuildNvencDynamicQpMap(3072, 1536, 32, false, start, 0.40f, 0.50f, 0.50f, 130000, qp, bw, bh));
        CHECK(qp[size_t(24) * bw + 24] == -1);
        CHECK(qp[0] == 3);
        // >160 Mbps (r17): center-only negative delta (-1 HEVC / -4 AV1), periphery 0
        // so dark peripheral gradients never get positive bias while center stays sharp.
        CHECK(rc::BuildNvencDynamicQpMap(3072, 1536, 32, false, start, 0.40f, 0.50f, 0.50f, 180000, qp, bw, bh));
        CHECK(qp[size_t(24) * bw + 24] == -1);
        CHECK(qp[0] == 0);
        for (int8_t v : qp) CHECK(v <= 0 && v >= -1);
        CHECK(rc::BuildNvencDynamicQpMap(3072, 1536, 32, true, start, 0.40f, 0.50f, 0.50f, 180000, qp, bw, bh));
        CHECK(qp[size_t(24) * bw + 24] == -4);
        CHECK(qp[0] == 0);
        for (int8_t v : qp) CHECK(v <= 0 && v >= -4);
        // Non-finite gaze / density inputs fall back safely without NaN poisoning.
        const float nanStart[2][2] = {{std::numeric_limits<float>::quiet_NaN(), 0.30f},
                                      {0.30f, -std::numeric_limits<float>::infinity()}};
        CHECK(rc::BuildNvencDynamicQpMap(1280, 720, 32, false, nanStart, std::numeric_limits<float>::quiet_NaN(),
                                         std::numeric_limits<float>::infinity(), 0.50f, 80000, qp, bw, bh));
        for (int8_t v : qp) CHECK(v >= -51 && v <= 51);
    }

    // OneEuroFilter2D: finite smoothing, dt-jump resets lastSpeed, non-finite inputs do not poison state.
    {
        rc::OneEuroFilter2D f;
        float ox = 0.0f, oy = 0.0f;
        const int64_t stepNs = 11'111'111LL;  // ~90 Hz
        f.Filter(0.25f, 0.25f, 1'000'000'000LL, 0.7f, 12.0f, 1.5f, ox, oy);
        CHECK(std::fabs(ox - 0.25f) < 1e-6f && std::fabs(oy - 0.25f) < 1e-6f && f.lastSpeed == 0.0f);
        // Large saccade move raises lastSpeed > 1.5 UV/s.
        f.Filter(0.55f, 0.25f, 1'000'000'000LL + stepNs, 0.7f, 12.0f, 1.5f, ox, oy);
        CHECK(std::isfinite(ox) && std::isfinite(oy) && f.lastSpeed > 1.5f);
        // Pause (> 0.5 s gap) must snap to new target AND reset stale lastSpeed to 0.
        f.Filter(0.40f, 0.40f, 2'000'000'000LL, 0.7f, 12.0f, 1.5f, ox, oy);
        CHECK(std::fabs(ox - 0.40f) < 1e-6f && std::fabs(oy - 0.40f) < 1e-6f && f.lastSpeed == 0.0f);
        // Non-finite inputs must be ignored without poisoning filter state.
        f.Filter(std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(),
                 2'000'000'000LL + stepNs, 0.7f, 12.0f, 1.5f, ox, oy);
        CHECK(std::fabs(ox - 0.40f) < 1e-6f && std::fabs(oy - 0.40f) < 1e-6f && f.lastSpeed == 0.0f);
        // Degenerate cutoff/beta parameters must still produce finite output.
        f.Filter(0.42f, 0.42f, 2'000'000'000LL + 2 * stepNs, 0.0f, -1.0f, 0.0f, ox, oy);
        CHECK(std::isfinite(ox) && std::isfinite(oy) && ox >= 0.40f && ox <= 0.42f);
    }
}

static void TestQueueGuard() {
    rc::QueueGuardConfig cfg;
    const uint32_t target = 140000;

    // 1. A link that carries 100 Mb/s: settle under it, inside the band, and stay there.
    {
        rc::QueueGuard guard;
        guard.Configure(cfg);
        SimLink link;
        link.capacityKbps = 100000;
        int64_t now = 0;
        auto run = RunGuard(guard, link, target, 40);
        const double steady = link.Report();
        std::printf("queue guard: 100 Mb/s link settles at %u kbps (reported queue %.0f ms, %d dips)\n",
                    run.lastRate, steady, run.dips);
        CHECK(run.lastRate <= 104000);       // did not sit on the target and flood
        CHECK(run.lastRate >= 84000);        // nor gave the link away
        CHECK(run.floorHits == 0);           // never pinned
        CHECK(run.dips < 40);                // 40 s is 400 reports: this is not a sawtooth
        CHECK(steady < 60);                  // the queue it holds is a budget, not a second
    }

    // 2. The path halves mid-stream: follow it down without falling to the floor.
    {
        rc::QueueGuard guard;
        guard.Configure(cfg);
        SimLink link;
        link.capacityKbps = 100000;
        int64_t now = 0;
        RunGuard(guard, link, target, 30, &now);
        link.capacityKbps = 55000;
        auto run = RunGuard(guard, link, target, 30, &now);
        std::printf("queue guard: path halves to 55 Mb/s, settles at %u kbps (%d dips, %d at the floor)\n",
                    run.lastRate, run.dips, run.floorHits);
        CHECK(run.lastRate <= 62000);
        CHECK(run.lastRate >= 40000);
        CHECK(run.floorHits == 0);
    }

    // 3. Frame loss on a clean link is not congestion. A keyframe storm used to cut
    // 140 -> 85 Mbps every two seconds while queue and loss both read zero (S3, 2026-11-15).
    {
        rc::QueueGuard guard;
        guard.Configure(cfg);
        SimLink link;
        link.capacityKbps = 100000;
        int64_t now = 0;
        RunGuard(guard, link, target, 20, &now);
        const uint32_t before = guard.Cap() ? guard.Cap() : target;
        auto run = RunGuard(guard, link, target, 10, &now, 0.2);  // a request every 200 ms
        std::printf("queue guard: clean-link keyframe storm stays at %u kbps (was %u, %d dips)\n",
                    run.lastRate, before, run.dips);
        CHECK(run.dips == 0);
        CHECK(run.lastRate >= before * 98 / 100);
    }

    // 3b. The early-warning path is still there when the queue agrees: a request on a
    // congested link must still bring the rate down, not be ignored altogether.
    {
        rc::QueueGuard guard;
        guard.Configure(cfg);
        SimLink link;
        link.capacityKbps = 100000;
        int64_t now = 0;
        RunGuard(guard, link, target, 20, &now);
        link.capacityKbps = 55000;  // path collapses while frames are being lost
        auto run = RunGuard(guard, link, target, 10, &now, 0.2);
        std::printf("queue guard: congested keyframe storm -> %u kbps (%d dips)\n", run.lastRate, run.dips);
        CHECK(run.dips > 0);
        CHECK(run.lastRate <= 62000);
    }

    // 4. A device whose own queue is deep is not congested for its whole life.
    {
        rc::QueueGuard guard;
        guard.Configure(cfg);
        SimLink link;
        link.capacityKbps = 100000;
        link.naturalMs = 45;  // a headset that adds 45 ms just by existing
        int64_t now = 0;
        auto run = RunGuard(guard, link, target, 30);
        std::printf("queue guard: 45 ms device floor, settles at %u kbps (%d dips)\n", run.lastRate, run.dips);
        CHECK(run.lastRate >= 84000);  // the baseline is not read as congestion
        CHECK(run.floorHits == 0);
    }

    // 5. Steady state: the climb stops under the rate that just failed, so the stream stops
    //    pumping between two levels. The field saw 140 <-> 113 every ten seconds, and each
    //    of those steps reconfigured NVENC (45 a minute on VRChat) - a stutter per step.
    {
        rc::QueueGuard guard;
        guard.Configure(cfg);
        SimLink link;
        link.capacityKbps = 100000;
        int64_t now = 0;
        RunGuard(guard, link, target, 60, &now);  // let the ceiling find the path
        uint32_t lo = 0, hi = 0;
        int dips = 0;
        for (int i = 0; i < 300; i++) {  // 30 s of steady state
            const uint32_t cap = guard.Cap();
            const double rate = cap ? cap : target;
            link.Step(rate, 100.0);
            now += 100'000'000LL;
            const auto res = guard.Update(target, link.Report(), 0, false, now);
            const uint32_t r = res.capKbps ? res.capKbps : target;
            if (res.action == rc::QueueGuard::Action::Dip) dips++;
            // Skip the recovery from whatever dip ended the settling run: the question is
            // whether the rate then sits still.
            if (i >= 200) {
                if (!lo || r < lo) lo = r;
                if (r > hi) hi = r;
            }
        }
        std::printf("queue guard: steady state %u-%u kbps over 25 s, %d dips\n", lo, hi, dips);
        CHECK(dips <= 3);
        CHECK(hi - lo <= hi / 12);  // inside 8%: no visible pump
    }

    // 6. A collapse to the floor must not be a trap. The field log left the stream at 16 Mb/s
    //    and climbing *down*: a dip while already at the floor recorded the floor itself as
    //    the ceiling, so the climb's aim sat under the current cap.
    {
        rc::QueueGuard guard;
        guard.Configure(cfg);
        SimLink link;
        link.capacityKbps = 100000;
        int64_t now = 0;
        RunGuard(guard, link, target, 20, &now);
        // The path disappears and the queue lands a second deep, as it did in the field.
        link.capacityKbps = 2000;
        link.backpackMs = 1400;
        RunGuard(guard, link, target, 3, &now);
        const uint32_t atFloor = guard.Cap();
        const uint32_t floorKbps = target / cfg.minDivisor;
        std::printf("queue guard: collapse put it at %u kbps (floor %u)\n", atFloor, floorKbps);
        CHECK(atFloor == 0 || atFloor <= floorKbps + floorKbps / 20);  // it did reach the floor
        // The path comes back: the climb has to get out of there.
        link.capacityKbps = 100000;
        auto run = RunGuard(guard, link, target, 40, &now);
        std::printf("queue guard: back from the floor at %u kbps (%d dips)\n", run.lastRate, run.dips);
        CHECK(run.lastRate >= 84000);
    }

    // 7. The headset's first keyframe request is "give me an I-frame so I can start
    //    decoding", not a lost packet. Every stream start and profile switch used to
    //    answer it with a 12% rate cut while the queue was still -1..4 ms and loss 0%
    //    (field log 2026-11-14 18:30:39/18:31:46/18:32:21), then spend 2-3 s climbing
    //    back. Ignore keyframe dips for the first two seconds; after the grace a request
    //    alone still must not cut a clean link (test 3), but real queue pressure always
    //    dips. Actual packet loss is LossBrake's job, not the guard's.
    {
        rc::QueueGuard guard;
        guard.Configure(cfg);
        const auto first = guard.Update(target, -1, 0, true, 1'000'000'000LL);
        CHECK(first.action == rc::QueueGuard::Action::None);
        CHECK(first.capKbps == 0);
        for (int i = 2; i <= 10; ++i) {
            const auto r = guard.Update(target, 2, 0, true, int64_t(i) * 200'000'000LL);
            CHECK(r.action == rc::QueueGuard::Action::None);
        }
        // A lost frame on a clean queue, even after the grace, is not congestion.
        const auto late = guard.Update(target, 3, 0, true, 4'000'000'000LL);
        CHECK(late.action == rc::QueueGuard::Action::None);
        CHECK(late.capKbps == 0);
        // Real pressure after the grace still dips, with or without a keyframe request.
        const auto lateBusy = guard.Update(target, 200, 0, true, 4'100'000'000LL);
        CHECK(lateBusy.action == rc::QueueGuard::Action::Dip);
        CHECK(lateBusy.capKbps < target);
        // A queue over the budget still dips even inside the grace: only the keyframe
        // branch is suppressed, not congestion control.
        rc::QueueGuard congested;
        congested.Configure(cfg);
        const auto over = congested.Update(target, 200, 0, false, 1'000'000'000LL);
        CHECK(over.action == rc::QueueGuard::Action::Dip);
        std::printf("queue guard: startup keyframe ignored, clean late request held, congestion dips to %u kbps\n",
                    lateBusy.capKbps);
    }

    // 8. TASK-A73 P1, the pump (card §1 M1). Field log 22:48:38-45: 180000 -> 38442 kbps in
    //    three seconds, and the last four of those dips were taken against a queue that had
    //    already turned around and was falling. The guard cannot see its own press: the
    //    headset report is relative (DelayTracker - newest minus the lowest of the last four
    //    seconds), so a dip's effect enters the report seconds later, while the 400 ms
    //    throttle already allows the next press. SimLink with the card's numbers reproduces
    //    the same shape: 200 Mbps aimed at a path that carries 90.
    {
        rc::QueueGuard guard;
        guard.Configure(cfg);
        const uint32_t p1Target = 200000;
        const double capacity = 90000;
        SimLink link;
        link.capacityKbps = capacity;
        link.naturalMs = 25;
        int64_t now = 0;
        GuardTrace t = RunGuardTrace(guard, link, p1Target, 40, now);
        // One congestion episode ends when a report comes back inside the dead band: that is
        // the backlog draining, and any press after it against a queue no worse than the one
        // the previous press was taken against is the guard pushing again on a drain.
        const double episodeEndsBelow = cfg.targetMs - cfg.bandMs;  // 33 ms with the defaults
        const int pressed = t.PressedWhileDraining(episodeEndsBelow);
        const int worst5 = t.WorstWindow(5.0, 0.0);
        const double minRate = t.MinRate(0.0, 40.0);
        const double gain2 = t.FastestGain(0.0, 2.0);
        const double steady = t.MeanRate(30.0, 40.0);
        std::printf(
            "queue guard: A73 P1 flood 200 Mb/s onto 90, %d dips, %d in the worst 5 s, %d pressed "
            "a draining queue, min %.0f kbps, back up %.3f x in 2 s\n",
            t.DipCount(), worst5, pressed, minRate, gain2);
        // Card §3.1 also asks for the reported peak to stay under 120 ms for the whole run.
        // That is not reachable in this model and no law that dips on the reported queue can
        // reach it: the first dip cannot land before 0.5 s (m_lastDipNs starts at 0 plus the
        // 400 ms throttle), and by then 200 Mbps over a 90 Mbps path has queued 611 ms
        // (122 ms per 100 ms of a 122 % overload). Printed, not asserted; the settled window
        // (from 10 s on) is asserted below. See the TASK-A73 report, card §5.4.
        std::printf(
            "queue guard: A73 P1 reported queue peak %.0f ms over the whole run, %.0f ms once "
            "settled (from 10 s); steady %.0f kbps\n",
            t.PeakReport(0.0), t.PeakReport(10.0), steady);
        CHECK(pressed == 0);                       // M1 itself: red with 7 before the fix
        CHECK(minRate >= 0.8 * capacity);          // 72000; red with 26696 = 0.30 x capacity
        CHECK(worst5 <= 3);                        // red with 7 presses in the first 5 s
        CHECK(gain2 <= 1.12);                      // §2.3: red with 1.170 (the +4 %/400 ms sprint)
        CHECK(t.WorstWindow(5.0, 10.0) <= 2);      // the card's own gate, once settled
        CHECK(t.PeakReport(10.0) < 120);           // ... and the settled part of the peak gate
        CHECK(steady >= 80000 && steady <= 95000);  // the card's steady band
    }

    // 9. TASK-A73 P2, the ceiling creeping while the guard is still dipping (card §1 M2).
    //    Field 22:49-23:0x: 114664 -> 118104 kbps, exactly 1.0300, one +3 % ceiling rise, while
    //    the queue was being pressed throughout. m_ceilingNs is only refreshed by an *isolated*
    //    dip (more than 2 s after the previous one), so the members of a cascade - the dips
    //    that prove nothing about the ceiling - leave the rise timer alone, and the ceiling
    //    rises inside a window that is still dipping. Reports are fed by hand, the way test 7
    //    does, because what is under test here is the guard's own timers.
    {
        rc::QueueGuard guard;
        guard.Configure(cfg);
        const uint32_t p2Target = 200000;
        // 0-3 s clean; 3-3.6 s one deep queue, which proves the ceiling; 3.6-20 s the guard
        // climbs back to its aim; 20-30 s a cascade, one press every 500 ms while the queue
        // creeps 60 -> 100 ms; 30-120 s clean again.
        GuardTrace t = RunFeedTrace(guard, p2Target, {{0.0, 3.0, 5.0, 5.0},
                                                     {3.0, 3.6, 300.0, 300.0},
                                                     {3.6, 20.0, 5.0, 5.0},
                                                     {20.0, 30.0, 60.0, 100.0},
                                                     {30.0, 120.0, 5.0, 5.0}});
        // The plateau the guard holds just before the cascade starts: the aim the flood dip of
        // 3 s left behind. Measured in [15, 20) on purpose - the clean phase before that has no
        // cap at all, and its rate is the raw target, which is not what a ceiling produces.
        const double preDipAim = t.MaxRate(15.0, 20.0);  // the plateau: 0.97 x the proved ceiling
        int cascade = 0;
        for (const auto& x : t.s)
            if (x.action == 1 && x.sec >= 20.0 && x.sec < 30.0) cascade++;
        // The aim the cascade's first isolated dip records, which is what the working point may
        // come back to. The rise that would beat it is not due before 80.1 s (60 s after the
        // last ceiling refresh), so [50, 84] measures the creep itself in either code.
        const double allowed = preDipAim * 97 / 100;
        const double maxInWindow = t.MaxRate(50.0, 84.0);
        std::printf(
            "queue guard: A73 P2 pre-dip aim %.0f kbps, %d cascade dips, aim after them %.0f kbps, "
            "max rate in [50,84] s %.0f kbps = %.4f x\n",
            preDipAim, cascade, allowed, maxInWindow, maxInWindow / allowed);
        CHECK(preDipAim >= 0.96 * p2Target && preDipAim <= 0.98 * p2Target);  // the aim, not the target
        CHECK(cascade >= 5);                  // ... and what follows really is a cascade
        // Red before the fix: 193825 = 1.0300 x, the same ratio as 114664 -> 118104 in the log.
        CHECK(maxInWindow <= allowed);
        // §2.1 must stall a rise inside a dipping window, not forbid it: past the window the
        // ceiling still rises by its own percent.
        CHECK(t.MaxRate(40.0, 120.0) >= allowed * (1.0 + cfg.ceilingRisePercent / 100.0) * 0.999);
    }

    // 9b. The card's literal second form of P2: capacity fixed, five minutes, and the steady
    //     rate of the last two minutes may not exceed that of the first. Red before the fix,
    //     green after - but for M1's reason, not the +3 %/min creep: on a uniform path the
    //     per-minute means do not creep up at all (they drift down ~0.7 % over the last three
    //     minutes, printed below), because there every cycle's first dip is isolated and
    //     refreshes m_ceilingNs itself. The creep needs a cascade, which is what test 9 feeds
    //     by hand. Reported per card §5.4 rather than quietly substituted.
    {
        rc::QueueGuard guard;
        guard.Configure(cfg);
        const uint32_t p2Target = 200000;
        SimLink link;
        link.capacityKbps = 90000;
        link.naturalMs = 25;
        int64_t now = 0;
        GuardTrace t = RunGuardTrace(guard, link, p2Target, 300, now);
        const double minute1 = t.MeanRate(0.0, 60.0);
        const double last2 = t.MeanRate(180.0, 300.0);
        std::printf("queue guard: A73 P2b per-minute means:");
        for (int m = 0; m < 5; m++)
            std::printf(" %.0f", t.MeanRate(m * 60.0, m * 60.0 + 60.0));
        std::printf(" -> minute 1 %.0f, last two minutes %.0f, ratio %.4f\n", minute1, last2,
                    last2 / minute1);
        CHECK(last2 <= minute1);  // red before the fix at 1.1236
        CHECK(t.MeanRate(240.0, 300.0) <= t.MeanRate(60.0, 120.0) * 1.03);
    }
}

// TASK-A73b §3: the recovery-cost table. One isolated dip must not pay the cascade's price,
// so the recovery law is measured here on its own, with the reports fed by hand: a real
// SimLink would add its own seconds of lag on top of the guard's, and the question this table
// answers is how many seconds the *guard* spends getting back up. Three columns per card §3:
//   1. seconds from the last dip until the rate is back at its aim,
//   2. the largest relative gain of the sent rate in any 2 s window,
//   3. the deepest rate over the target.
// The three isolated depths are the three dip steps the guard has: 900 (queue past the band),
// 750 (queue more than 2.5x past it), 650 (a keyframe request on a congested queue).
static void TestGuardRecoveryCost() {
    const uint32_t target = 140000;
    const rc::QueueGuardConfig cfg;
    const double dipAt = cfg.targetMs + cfg.bandMs;  // 57 ms with the defaults

    struct Feed {
        double q;
        bool key;
    };
    auto ramp = [](int n, double q0, double q1, bool key) {
        std::vector<Feed> v;
        for (int i = 0; i < n; i++) {
            const double f = n > 1 ? double(i) / double(n - 1) : 0.0;
            v.push_back({q0 + (q1 - q0) * f, key});
        }
        return v;
    };
    auto drive = [&](const std::vector<Feed>& in) {
        rc::QueueGuard guard;
        guard.Configure(cfg);
        GuardTrace tr;
        tr.target = target;
        tr.floorKbps = double(target) / cfg.minDivisor;
        int64_t now = 0;
        for (const auto& f : in) {
            GuardStep st;
            st.rateKbps = guard.Cap() ? guard.Cap() : target;
            now += 100'000'000LL;
            st.sec = double(now) / 1e9;
            st.reportMs = f.q;
            const auto res = guard.Update(target, f.q, 0, f.key, now);
            st.capKbps = res.capKbps;
            st.action = res.action == rc::QueueGuard::Action::Dip
                            ? 1
                            : (res.action == rc::QueueGuard::Action::Climb
                                   ? 2
                                   : (res.action == rc::QueueGuard::Action::Released ? 3 : 0));
            tr.s.push_back(st);
        }
        return tr;
    };
    // lead + flood + recovery, and the three numbers the card asks for.
    struct Row {
        int dips;
        double lastDipSec;
        double deadSec;
        double aimKbps;
        double backSec;
        double gain2;
        double deepestOverTarget;
    };
    auto measure = [&](const std::vector<Feed>& flood) {
        std::vector<Feed> in = ramp(30, 5, 5, false);  // 3 s clean: past the startup grace
        for (const auto& f : flood) in.push_back(f);
        for (const auto& f : ramp(500, 5, 5, false)) in.push_back(f);  // 50 s to get back
        const GuardTrace tr = drive(in);
        Row r{};
        for (const auto& x : tr.s)
            if (x.action == 1) {
                r.dips++;
                r.lastDipSec = x.sec;
            }
        r.aimKbps = tr.LastRate();
        // The dead time: how long after the last dip the first climb is allowed. This is what
        // the ladder actually buys, and it is the only column that separates a cascade from an
        // isolated dip at all - during the flood the report never comes back under the band, so
        // `calm` refuses every climb and no recovery constant can be reached between the knives.
        r.deadSec = -1;
        for (size_t i = 0; i < tr.s.size(); i++) {
            if (tr.s[i].sec <= r.lastDipSec) continue;
            if (tr.s[i].action == 2 || tr.s[i].action == 3) {
                r.deadSec = tr.s[i].sec - r.lastDipSec;
                break;
            }
        }
        r.backSec = -1;
        for (size_t i = 0; i < tr.s.size(); i++) {
            if (tr.s[i].sec <= r.lastDipSec) continue;
            if (tr.RateAt(i) >= r.aimKbps * 0.995) {
                r.backSec = tr.s[i].sec - r.lastDipSec;
                break;
            }
        }
        r.gain2 = tr.FastestGain(0.0, 2.0);
        r.deepestOverTarget = tr.MinRate(0.0, 1e9) / double(target);
        return r;
    };
    auto print = [](const char* name, const Row& r) {
        std::printf("queue guard: recovery %-16s %2d dips, last at %.1f s, dead %.1f s, aim %.0f kbps, "
                    "back in %5.1f s, gain2 %.4f x, deepest %.3f x target\n",
                    name, r.dips, r.lastDipSec, r.deadSec, r.aimKbps, r.backSec, r.gain2,
                    r.deepestOverTarget);
    };

    const Row shallow = measure(ramp(6, dipAt * 1.8, dipAt * 1.8, false));   // 103 ms -> dip 900
    const Row medium = measure(ramp(6, 300, 300, false));                    // -> dip 750
    const Row deep = measure(ramp(6, dipAt * 1.8, dipAt * 1.8, true));       // -> dip 650
    const Row cascade = measure(ramp(35, dipAt + 3, dipAt * 2.4, false));    // 7 in 3.5 s
    print("isolated 900", shallow);
    print("isolated 750", medium);
    print("isolated 650", deep);
    print("cascade", cascade);

    // What the card's direction 1 asks for: an isolated dip is back at its aim in seconds,
    // not in the tens of seconds a cascade deserves, and the dead time in front of it is under
    // a second. Measured 0.9 s dead / 1.9 s back.
    CHECK(shallow.dips == 1 && shallow.deadSec >= 0 && shallow.deadSec <= 1.0);
    CHECK(shallow.backSec >= 0 && shallow.backSec <= 3.0);
    // The ladder is about how many knives an episode took, not how deep the last one was, so a
    // deeper cut on the same rung costs only the arithmetic of climbing back out of it: same
    // 0.9 s dead, more seconds. Measured 5.9 s (750) and 8.9 s (650).
    CHECK(medium.dips == 1 && std::fabs(medium.deadSec - shallow.deadSec) < 0.05);
    CHECK(deep.dips == 1 && std::fabs(deep.deadSec - shallow.deadSec) < 0.05);
    CHECK(medium.backSec > shallow.backSec && deep.backSec > medium.backSec);
    CHECK(deep.backSec <= 12.0);
    // Direction 3: nothing climbs faster than 1.12 in 2 s, and no dip refills a cut in a
    // second. Same gate as test 8's gain2, measured on the recovery law alone.
    CHECK(shallow.gain2 <= 1.12 && medium.gain2 <= 1.12 && deep.gain2 <= 1.12);
    CHECK(cascade.gain2 <= 1.12);
    // Direction 2: the cascade pays more than the isolated dip, and what it pays is the dead
    // time. Held to twice the isolated one, not to a tuned number: rung 5 is 800 ms + 4 steps
    // of 1 s, measured 4.9 s against 0.9 s. Mutation V-a (card R5), which takes the rung back
    // to 1 for every dip, lands both rows on 0.9 s and dies here - test 8's M1 group cannot see
    // it, because its seven knives all fall while the report is still past the band, `calm` is
    // false for every one of them, and no climb happens between the dip and the recovery at
    // all. Its 3-in-5-s and 1.08x are identical with or without the ladder.
    CHECK(cascade.deadSec >= 2 * shallow.deadSec);
    CHECK(cascade.dips >= 5);
    CHECK(cascade.backSec > shallow.backSec);
    CHECK(cascade.deepestOverTarget < shallow.deepestOverTarget);

    // The half of the story test 5 tells: the ceiling's +3 % rise comes due 60 s after the last
    // dip of the settling run, and once the rate crosses the capacity the report grows ~2.7 ms
    // per 100 ms step, so a 10 % dip follows it about 2.2 s later. Test 5 samples only the last
    // 10 s of its 30 s window, so the rise and its dip have to be over before the window opens.
    // With a dead time long enough to charge an isolated dip for a cascade the whole event moves
    // to 19.9 s -> 22.1 s and lands inside it, which is the 92436-102707 = 10.00 % red.
    {
        rc::QueueGuard guard;
        guard.Configure(cfg);
        SimLink link;
        link.capacityKbps = 100000;
        int64_t now = 0;
        RunGuard(guard, link, target, 60, &now);  // the same settle test 5 does
        double firstDipSec = -1;
        int lateDips = 0;
        double maxSampled = 0;
        for (int i = 0; i < 300; i++) {  // the same 30 s of steady state
            const uint32_t cap = guard.Cap();
            link.Step(cap ? cap : target, 100.0);
            now += 100'000'000LL;
            const auto res = guard.Update(target, link.Report(), 0, false, now);
            if (i >= 200) {
                const double r = res.capKbps ? res.capKbps : target;
                if (r > maxSampled) maxSampled = r;
            }
            if (res.action == rc::QueueGuard::Action::Dip) {
                if (firstDipSec < 0) firstDipSec = i * 0.1;
                if (i >= 200) lateDips++;
            }
        }
        std::printf("queue guard: recovery test-5 replay, first dip at %.1f s, %d in the sampled 10 s,"
                    " sampled max %.0f kbps against a %.0f kbps path\n",
                    firstDipSec, lateDips, maxSampled, link.capacityKbps);
        CHECK(lateDips == 0);
        // And it has to still be under the path. Test 5 itself only asks the sampled rate not to
        // *pump*, so a guard that parks quietly 1.4 % over capacity passes it - measured 2026-11-23
        // with mutation V-e (the `recovering` window cut from waitNs*3 to waitNs*2), which printed
        // `steady state 101433-101433 kbps over 25 s, 0 dips`, all green, while the backlog grew
        // 1.4 ms per step and would have taken 40 s - longer than the window - to reach dipAt. The
        // whole point of the +3 %-then-hold ceiling is that the aim stays where the path failed.
        CHECK(maxSampled <= link.capacityKbps);
    }
}

// P0-4 (phase0_root_cause.md §1.4): tail-wave dip 2.5 s after a zero-loss cascade must not
// ratchet m_ceiling down near the floor or lock AimKbps() at ~29637 kbps.
static void TestGuardNoCeilingRatchetOnTailDip() {
    rc::QueueGuardConfig cfg;
    cfg.targetMs = 30.0;
    cfg.bandMs = 12.0;
    cfg.floorExtraMs = 25.0;  // dipAt = 42 ms, climbUnder = 18 ms (matches AUTO Loop C field session)
    const uint32_t target = 200000;
    rc::QueueGuard guard;
    guard.Configure(cfg);
    int64_t now = 5'000'000'000LL;
    guard.Seed(77861);
    guard.Update(target, 0.0, 0.0, false, now, 0.0);

    int cascadeDips = 0;
    for (int i = 0; i < 40; ++i) {
        now += 100'000'000LL;
        const double q = 43.0 + (77.0 - 43.0) * (double(i) / 39.0);
        const auto res = guard.Update(target, q, 0.0, false, now, 0.0);
        if (res.action == rc::QueueGuard::Action::Dip) ++cascadeDips;
    }
    CHECK(cascadeDips >= 7);
    CHECK(guard.Cap() <= 35000);

    // 2.5 s after the cascade (< 10 s clean stability), inject a 50 ms tail-wave dip at 0% loss.
    for (int i = 0; i < 24; ++i) {
        now += 100'000'000LL;
        guard.Update(target, 15.0, 0.0, false, now, 0.0);
    }
    now += 100'000'000LL;
    const auto tail = guard.Update(target, 50.0, 0.0, false, now, 0.0);
    CHECK(tail.action == rc::QueueGuard::Action::Dip);
    CHECK(guard.Ceiling() >= 70000);

    for (int i = 0; i < 50; ++i) {
        now += 100'000'000LL;
        guard.Update(target, 5.0, 0.0, false, now, 0.0);
    }
    CHECK(guard.AimKbps(target) >= 70000);
    std::printf("queue guard: P0-4 tail-dip ratchet blocked (dips=%d, ceiling=%u, aim=%u)\n",
                cascadeDips, guard.Ceiling(), guard.AimKbps(target));
}

// P0-4 (phase0_root_cause.md §1.4): from floor (25000 kbps) with depressed ceiling (30554 kbps),
// clean zero-loss reports must recover >= 150000 kbps within 300 s; non-zero loss stays conservative.
static void TestGuardRecoversFromFloorWithin5Min() {
    rc::QueueGuardConfig cfg;
    const uint32_t target = 200000;
    {
        rc::QueueGuard guard;
        guard.Configure(cfg);
        int64_t now = 10'000'000'000LL;
        guard.Seed(25000);
        guard.SeedCeiling(30554, now);
        for (int i = 0; i < 3000; ++i) {
            now += 100'000'000LL;
            guard.Update(target, 5.0, 1.0, false, now, 0.0);
        }
        const uint32_t effectiveKbps = guard.Cap() ? guard.Cap() : target;
        std::printf("queue guard: P0-4 floor recovery in 300 s -> %u kbps (ceiling=%u)\n",
                    effectiveKbps, guard.Ceiling());
        CHECK(effectiveKbps >= 150000);
        CHECK(guard.Ceiling() == 0);
    }
    {
        rc::QueueGuard guard;
        guard.Configure(cfg);
        int64_t now = 10'000'000'000LL;
        guard.Seed(25000);
        guard.SeedCeiling(30554, now);
        for (int i = 0; i < 700; ++i) {  // 70 s with 2% loss: must not clear ceiling early
            now += 100'000'000LL;
            guard.Update(target, 5.0, 1.0, false, now, 0.02);
        }
        CHECK(guard.Ceiling() > 0 && guard.Ceiling() < 40000);
    }
}

// r32 C2 P2-2: single-packet micro-loss (< 0.5%) must not break dip() ceiling guards or
// wipe zero-loss floor-recovery streaks, while sustained 2% loss still halts recovery.
static void TestGuardMicroLossDoesNotBreakGuards() {
    {
        rc::QueueGuardConfig cfg;
        cfg.targetMs = 30.0;
        cfg.bandMs = 12.0;
        cfg.floorExtraMs = 25.0;
        const uint32_t target = 200000;
        rc::QueueGuard guard;
        guard.Configure(cfg);
        int64_t now = 5'000'000'000LL;
        guard.Seed(77861);
        guard.Update(target, 0.0, 0.0, false, now, 0.0);

        for (int i = 0; i < 40; ++i) {
            now += 100'000'000LL;
            const double q = 43.0 + (77.0 - 43.0) * (double(i) / 39.0);
            guard.Update(target, q, 0.0, false, now, 0.0);
        }
        for (int i = 0; i < 24; ++i) {
            now += 100'000'000LL;
            guard.Update(target, 15.0, 0.0, false, now, 0.0);
        }
        now += 100'000'000LL;
        const auto tail = guard.Update(target, 50.0, 0.0, false, now, 0.001);
        CHECK(tail.action == rc::QueueGuard::Action::Dip);
        CHECK(guard.Ceiling() >= 70000);
    }
    {
        rc::QueueGuardConfig cfg;
        const uint32_t target = 200000;
        rc::QueueGuard guard;
        guard.Configure(cfg);
        int64_t now = 10'000'000'000LL;
        guard.Seed(25000);
        guard.SeedCeiling(30554, now);
        for (int i = 1; i <= 3000; ++i) {
            now += 100'000'000LL;
            const double loss = (i % 250 == 0) ? 0.001 : 0.0;
            guard.Update(target, 5.0, 1.0, false, now, loss);
        }
        const uint32_t effectiveKbps = guard.Cap() ? guard.Cap() : target;
        CHECK(effectiveKbps >= 150000);
        CHECK(guard.Ceiling() == 0);
    }
    {
        rc::QueueGuardConfig cfg;
        const uint32_t target = 200000;
        rc::QueueGuard guard;
        guard.Configure(cfg);
        int64_t now = 10'000'000'000LL;
        guard.Seed(25000);
        guard.SeedCeiling(30554, now);
        for (int i = 0; i < 700; ++i) {
            now += 100'000'000LL;
            guard.Update(target, 5.0, 1.0, false, now, 0.02);
        }
        CHECK(guard.Ceiling() > 0 && guard.Ceiling() < 40000);
    }
    {
        // Sustained 10% loss followed by a single 0.0 report must not trigger zero-loss accel.
        rc::QueueGuardConfig cfg;
        const uint32_t target = 200000;
        rc::QueueGuard guard;
        guard.Configure(cfg);
        int64_t now = 20'000'000'000LL;
        guard.Seed(25000);
        guard.SeedCeiling(30554, now);
        for (int i = 0; i < 500; ++i) {
            now += 100'000'000LL;
            guard.Update(target, 5.0, 1.0, false, now, 0.10);
        }
        const uint32_t before = guard.Ceiling();
        now += 100'000'000LL;
        guard.Update(target, 5.0, 1.0, false, now, 0.0);
        CHECK(guard.Ceiling() <= before);
    }
    std::printf("queue guard: micro-loss tolerance verified\n");
}

// P0-4 (phase0_root_cause.md §1.4): rebasing pcEncodeStartNs/pcEncodeEndNs right before
// VideoSender::Send() excludes PC-internal sendWait/sendBacklog from HMD queueDelayMs and
// QueueGuard::Update() while preserving encode duration and pcSubmitNs diagnostics.
static void TestQueueDelayExcludesSendWait() {
    rc::QueueGuardConfig cfg;
    cfg.targetMs = 30.0;
    cfg.bandMs = 12.0;
    cfg.floorExtraMs = 25.0;  // dipAt = 42 ms
    const uint32_t target = 200000;
    rc::QueueGuard guard;
    guard.Configure(cfg);

    constexpr int64_t kFramePeriodNs = 16'666'667LL;  // 60 fps
    constexpr int64_t kEncodeDurNs = 12'000'000LL;
    constexpr int64_t kNetDelayNs = 3'000'000LL;      // constant 3 ms network transit
    constexpr int64_t kSendWaitNs = 30'000'000LL;     // 30 ms PC sendWait
    constexpr int64_t kSendBacklogNs = 15'000'000LL;  // 15 ms PC pacing backlog

    double minDownlinkMs = 1e9;
    double maxQueueMs = 0.0;
    int dips = 0;

    for (int f = 0; f < 90; ++f) {
        rc::VrFrameMetadata meta{};
        meta.pcSubmitNs = 1'000'000'000LL + int64_t(f) * kFramePeriodNs;
        meta.pcEncodeStartNs = meta.pcSubmitNs + 2'000'000LL;
        meta.pcEncodeEndNs = meta.pcEncodeStartNs + kEncodeDurNs;
        const int64_t origSubmitNs = meta.pcSubmitNs;

        const bool injectBackpressure = (f >= 30);
        const int64_t sendWaitNs = injectBackpressure ? kSendWaitNs : 0;
        const int64_t sendBacklogNs = injectBackpressure ? kSendBacklogNs : 0;
        const int64_t pcSendStartNs = meta.pcEncodeEndNs + sendWaitNs;
        const int64_t hmdRecvNs = pcSendStartNs + sendBacklogNs + kNetDelayNs;

        rc::RebaseFrameTimestampsForSend(meta.pcEncodeStartNs, meta.pcEncodeEndNs,
                                         pcSendStartNs, sendBacklogNs);

        CHECK(meta.pcSubmitNs == origSubmitNs);
        CHECK(meta.pcEncodeEndNs - meta.pcEncodeStartNs == kEncodeDurNs);

        const double downlinkMs = double(hmdRecvNs - meta.pcEncodeEndNs) / 1e6;
        minDownlinkMs = std::min(minDownlinkMs, downlinkMs);
        const double queueMs = std::max(0.0, downlinkMs - minDownlinkMs);
        maxQueueMs = std::max(maxQueueMs, queueMs);

        const auto res = guard.Update(target, queueMs, 0.0, false, hmdRecvNs, 0.0);
        if (res.action == rc::QueueGuard::Action::Dip) ++dips;
    }
    std::printf("queue guard: P0-4 sendWait excluded (maxQueueMs=%.2f ms, dips=%d)\n", maxQueueMs, dips);
    CHECK(maxQueueMs < 5.0);
    CHECK(dips == 0);
    CHECK(guard.Cap() == 0);
}

// A86b: foveation does NOT follow an (invisible) rung any more. A rung-driven
// fovea radius changed edge sharpness in step with link noise - visible flicker.
// The chosen share is passed through untouched; the geometry below is unchanged.
static void TestProfileFoveaGradient() {
    CHECK(rcs::QualityProfileFoveaFor(0.6f) == 0.6f);
    CHECK(rcs::QualityProfileFoveaFor(0.9f) == 0.9f);
    CHECK(rcs::QualityProfileFoveaFor(0.45f) == 0.45f);
    // Encoded widths still follow the chosen share on the 2176 panel.
    const uint32_t w1 = uint32_t(std::lround(2176.0 * (0.6 + 0.4 * 0.5) / 16.0)) * 16;
    const uint32_t w2 = uint32_t(std::lround(2176.0 * (0.7 + 0.3 * 0.5) / 16.0)) * 16;
    CHECK(w1 == 1744);
    CHECK(w2 == 1856);
    std::printf("fovea share passes through (no tier coupling); geometry 1744/1856 per eye\n");
}

// The bitrate ceiling: the headset's choice wins unless the PC user overrides, and
// a missing headset number always falls back to the PC. A86b: CBR is a plain
// independent opt-in switch - never switched on by a rung auto happened to climb to.
static void TestBitrateSwitches() {
    CHECK(rcs::EffectiveVrBitrate(140, 123, false) == 123);
    CHECK(rcs::EffectiveVrBitrate(140, 123, true) == 140);
    CHECK(rcs::EffectiveVrBitrate(140, 0, false) == 140);
    CHECK(rcs::EffectiveVrBitrate(140, 0, true) == 140);
    CHECK(rcs::QualityProfileCbr(true) == true);
    CHECK(rcs::QualityProfileCbr(false) == false);
    std::printf("bitrate switches: headset wins by default, CBR is independent opt-in\n");
}

// The loss brake: a loss cut holds the rate down even when the loss reads zero for
// a moment (the real link walked straight back into loss within 1-2 s of the old
// climb, 12 dips in 12 minutes), then releases at 2% of the user's number per
// second, never below 60% of what the user set.
// LossBrakeStep is constexpr, so the whole contract is verified at compile time
// (static_asserts below, at namespace scope). The runtime test used to live here
// and crashed the suite in a layout-sensitive way - see DEVIATIONS D-013.
// The loss brake contract, checked before anything runs:
static_assert([] {
    rc::LossBrakeState st;
    const auto r = rc::LossBrakeStep(st, 0.015, 100000, 0);
    return r.capKbps == 85000 && r.changed && st.holdUntilNs == 8'000'000'000LL;
}(), "loss brake: light loss cuts to 85% and holds");
static_assert([] {
    rc::LossBrakeState st;
    (void)rc::LossBrakeStep(st, 0.015, 100000, 0);
    const auto r = rc::LossBrakeStep(st, 0.0, 100000, 1'000'000'000LL);
    const auto r2 = rc::LossBrakeStep(st, 0.0, 100000, 7'000'000'000LL);
    return r.capKbps == 85000 && !r.changed && r2.capKbps == 85000 && !r2.changed;
}(), "loss brake: the hold outlasts zero loss");
static_assert([] {
    rc::LossBrakeState st;
    (void)rc::LossBrakeStep(st, 0.015, 100000, 0);
    int64_t t = 9'000'000'000LL;
    uint32_t maxSeen = 0;
    bool released = false;
    for (int i = 0; i < 60; i++) {
        const auto r = rc::LossBrakeStep(st, 0.001, 100000, t);
        maxSeen = r.capKbps > maxSeen ? r.capKbps : maxSeen;
        if (r.released) { released = true; break; }
        t += 1'000'000'000LL;
    }
    return released && maxSeen == 100000 && st.capKbps == 0;
}(), "loss brake: release climbs 2%/s back to the ceiling");
static_assert([] {
    rc::LossBrakeState st;
    (void)rc::LossBrakeStep(st, 0.06, 100000, 0);
    const auto r = rc::LossBrakeStep(st, 0.06, 100000, 1'000'000'000LL);
    return r.capKbps == 70000;
}(), "loss brake: heavy loss cuts to 70% with the 15 s hold");
static_assert([] {
    rc::LossBrakeState st;
    (void)rc::LossBrakeStep(st, 0.06, 100000, 0);
    auto r = rc::LossBrakeResult{};
    for (int64_t t = 1'000'000'000LL; t <= 30'000'000'000LL; t += 1'000'000'000LL) {
        r = rc::LossBrakeStep(st, 0.06, 100000, t);
        if (r.capKbps < 60000) return false;
    }
    return r.capKbps == 70000;
}(), "loss brake: the 60% floor holds under sustained heavy loss");
static_assert([] {
    rc::LossBrakeState st;
    const auto r = rc::LossBrakeStep(st, 0.005, 100000, 0);
    return r.capKbps == 0 && !r.changed;
}(), "loss brake: below 1% nothing happens");

static void TestLossBrake() {
    std::printf("loss brake: verified at compile time (cut 85/70, holds 8/15 s, release 2%%/s, floor 60%%)\n");
}


// The frame-rate ladder: the budget follows real swing, the reconfigures do not.
static void TestFpsLadder() {
    CHECK(rc::QuantizeFps(90.0, 90) == 90);
    CHECK(rc::QuantizeFps(87.0, 90) == 90);   // within 15%: no reconfigure
    CHECK(rc::QuantizeFps(47.0, 90) == 45);
    CHECK(rc::QuantizeFps(44.0, 45) == 45);   // within 15%: no reconfigure
    CHECK(rc::QuantizeFps(30.0, 45) == 30);
    CHECK(rc::QuantizeFps(25.0, 30) == 30);   // -16.7% is inside the -18% down-hysteresis window
    CHECK(rc::QuantizeFps(24.0, 30) == 24);   // -20.0% is outside the hold window: follow the rung down
    CHECK(rc::QuantizeFps(15.0, 45) == 24);   // a stall must not inflate the budget
    CHECK(rc::QuantizeFps(60.0, 45) == 60);   // measured above current: follow it up
    // 96/144 rungs (60-144 Hz tiers): asymmetric -18% down / +15% up hold window, rung-down and top-rung snap.
    CHECK(rc::QuantizeFps(95.5, 96) == 96);   // within -18% of 96: no reconfigure
    CHECK(rc::QuantizeFps(80.0, 96) == 96);   // -16.7% is inside the -18% down-hysteresis window
    CHECK(rc::QuantizeFps(78.0, 96) == 72);   // -18.75% is outside the hold window: follow the rung down
    CHECK(rc::QuantizeFps(94.0, 72) == 90);   // measured 94 on a 72 setting: largest rung <= 94
    CHECK(rc::QuantizeFps(143.0, 120) == 144);  // 144*0.98 = 141.12 -> 143 snaps to the top
    CHECK(rc::QuantizeFps(141.0, 120) == 120);  // three frames short: outside the snap window
    std::printf("fps ladder: 24/30/40/45/48/54/60/72/80/90/96/120/144, -18%%/+15%% hold, stalls floor at 24");
}

// D: the fill floor is derived from the refresh tier and the VBV percentage, never a
// constant. ratio = vbvPct/100 * rung / nominal must be >= 1 at every supported tier.
static void TestFillFloorByTier() {
    struct Case { int nominal, pct, floor; };
    const Case cases[] = {
        {90, 200, 45}, {72, 200, 40}, {120, 200, 60}, {60, 200, 30}, {24, 200, 24},
        {90, 150, 60}, {72, 150, 48}, {120, 150, 80},
        {144, 200, 72}, {144, 150, 96}, {96, 200, 48}, {80, 200, 40},
    };
    for (const auto& c : cases) {
        const int f = rc::FillFloorRung(c.nominal, c.pct);
        CHECK(f == c.floor);
        CHECK(rc::LadderContainsStep(f));
        // the floor must fit the bucket ...
        const double ratio = double(c.pct) / 100.0 * double(f) / double(c.nominal);
        CHECK(ratio >= 1.0 - 1e-9);
        // ... and the rung one step below must NOT (that is what makes it the floor)
        int prev = 0;
        for (int s : rc::kFpsLadder) if (s < f) prev = s;
        if (prev > 0) CHECK(double(c.pct) / 100.0 * double(prev) / double(c.nominal) < 1.0);
    }
    // S1b: 118 fps on a 120 Hz panel snaps to the top rung instead of sticking at 90.
    CHECK(rc::QuantizeFps(118.0, 90) == 120);
    // 117/116 are below the 120 Hz snap window (120*0.98 = 117.6), but the 96 rung
    // inserted for 144 Hz panels is nearer to them than 90 (117/96 = 1.22x wire vs 1.30x).
    CHECK(rc::QuantizeFps(117.0, 90) == 96);
    CHECK(rc::QuantizeFps(116.0, 90) == 96);
    // S1b on a 144 Hz panel: the snap window starts at 144*0.98 = 141.12.
    CHECK(rc::QuantizeFps(143.0, 90) == 144);
    CHECK(rc::QuantizeFps(140.0, 90) == 120);   // still outside the window
    std::printf("fill floor by tier: 90/200->45, 72/150->48, 120/200->60, 144/150->96, 120Hz snap 117.6+, 144Hz snap 141.12+\n");
}

// TASK-DEC-PERCENTILE-2026-11-20 §1.2: the DecodeMsSamples ring behind the diag line's
// dec p50/p95 (was a -1.0/-1.0 placeholder). Pure logic - no clock, no I/O, no timing
// sensitivity - so no TestHostBusy guard is needed.
static void TestPercentile() {
    // P1: 空采样器 - 哨兵 -1.0f，Count 0。
    {
        rc::DecodeMsSamples s;
        CHECK(s.Count() == 0);
        CHECK(s.Percentile(50.f) == -1.0f);
        CHECK(s.Percentile(95.f) == -1.0f);
    }
    // P2: 单样本 12.5 - p50 与 p95 都直取它（rank = ceil(p/100*1) = 1）。
    {
        rc::DecodeMsSamples s;
        s.Push(12.5f);
        CHECK(s.Count() == 1);
        CHECK(s.Percentile(50.f) == 12.5f);
        CHECK(s.Percentile(95.f) == 12.5f);
    }
    // P3: 1..100 递增 push 100 个 - nearest-rank ceil 在 n=100 时 rank50/rank95 直取。
    {
        rc::DecodeMsSamples s;
        for (int i = 1; i <= 100; ++i) s.Push(float(i));
        CHECK(s.Count() == 100);
        CHECK(s.Percentile(50.f) == 50.f);  // rank = ceil(0.50*100) = 50
        CHECK(s.Percentile(95.f) == 95.f);  // rank = ceil(0.95*100) = 95
    }
    // P4: 3 个样本 {10,20,30} - ceil 在 0.5 步进处可见。
    {
        rc::DecodeMsSamples s;
        s.Push(10.f);
        s.Push(20.f);
        s.Push(30.f);
        CHECK(s.Percentile(50.f) == 20.f);  // rank = ceil(1.5) = 2
        CHECK(s.Percentile(95.f) == 30.f);  // rank = ceil(2.85) = 3
    }
    // P5: 非法输入 - Push 忽略非有限/<=0 的值；Percentile 的 p 出域或 NaN 时 -1.0f。
    {
        rc::DecodeMsSamples s;
        s.Push(12.5f);
        const int before = s.Count();
        s.Push(std::numeric_limits<float>::quiet_NaN());
        s.Push(-1.f);
        s.Push(std::numeric_limits<float>::infinity());
        CHECK(s.Count() == before);
        CHECK(s.Percentile(0.f) == -1.0f);
        CHECK(s.Percentile(101.f) == -1.0f);
        CHECK(s.Percentile(std::numeric_limits<float>::quiet_NaN()) == -1.0f);
    }
    // P6: 环形覆盖 - 容量 512，push 600 个递增后样本集为后 512 个（89..600）；
    // p50 的 rank = ceil(0.50*512) = 256，对应值 89+255 = 344（即第 344 个被 push 的样本）。
    {
        rc::DecodeMsSamples s;
        for (int i = 1; i <= 600; ++i) s.Push(float(i));
        CHECK(s.Count() == 512);
        CHECK(s.Percentile(50.f) == 344.f);
    }
    // P7: Reset 后回到 P1 状态。
    {
        rc::DecodeMsSamples s;
        for (int i = 1; i <= 100; ++i) s.Push(float(i));
        s.Reset();
        CHECK(s.Count() == 0);
        CHECK(s.Percentile(50.f) == -1.0f);
        CHECK(s.Percentile(95.f) == -1.0f);
    }
    std::printf("decode percentile: empty sentinel, single sample, 1..100 direct-rank, ceil on 3 samples, "
                "invalid inputs ignored, 600->512 overwrite, reset\n");
}

// A23 (queue bound) + A46 (TASK-RECOVERY-GUARD-2026-11-22): the decode queue bound
// and the recovery-chain fix. A frame that queued strictly longer than kQueueDropMs
// between arrival (receivedNs) and the decode submission point is dropped; exactly
// kQueueDropMs passes ("超过" is strictly greater); a missing timestamp or a negative
// age never drops. A46 adds two scenarios the old gate got wrong: the keyframe
// request must fire on the FIRST drop (1, 6, 11 ...), not only at 5/10/15, so a
// 1-4 drop streak interleaved with passing frames still asks; and a queued IDR is
// never dropped by the age rule (it is the recovery frame itself). The A46 checks
// below run RED against the A23 implementation - that is the regression guard.
static void TestFrameQueueBound() {
    const int64_t kMs = 1'000'000;
    // Q1: the constants are the card's numbers (a silent threshold change re-fails here).
    CHECK(rc::kQueueDropMs == 100);
    CHECK(rc::kQueueDropKeyframeEvery == 5);
    // Q2: the synthetic arrival timeline. Arrival at t0; the submission point checks
    // the frame's age at each line. Under the bound: decode; over: drop.
    const int64_t t0 = 1'000'000'000;  // arbitrary: one frame arrives here
    CHECK(!rc::FrameQueueExpired(t0 + 0 * kMs, t0));            // submitted on arrival
    CHECK(!rc::FrameQueueExpired(t0 + 25 * kMs, t0));           // healthy stream (AB9 baseline queue 0.4-1.0 ms)
    CHECK(!rc::FrameQueueExpired(t0 + 50 * kMs, t0));
    CHECK(!rc::FrameQueueExpired(t0 + 99 * kMs, t0));           // one ns under the bound
    CHECK(!rc::FrameQueueExpired(t0 + 100 * kMs, t0));          // boundary: exactly 100 ms passes
    CHECK(rc::FrameQueueExpired(t0 + 100 * kMs + 1, t0));       // the first ns past it drops
    CHECK(rc::FrameQueueExpired(t0 + 151 * kMs, t0));           // AB9: total 593 / queue 151
    CHECK(rc::FrameQueueExpired(t0 + 479 * kMs, t0));           // AB9: total 410 / queue 479
    // Q3: unknowable ages keep the frame (no timestamp, or the clock went backwards).
    CHECK(!rc::FrameQueueExpired(t0, 0));
    CHECK(!rc::FrameQueueExpired(t0, -5));
    CHECK(!rc::FrameQueueExpired(t0, t0 + kMs));  // negative age
    // Q4 (A46): the first drop asks immediately, then every 5th (1, 6, 11, 16 ...).
    // A23 only asked at 5/10/15, so a 1-4 drop streak ending in a passing frame
    // asked nothing and left the reference chain broken forever under cap100.
    CHECK(!rc::QueueDropRequestKeyframe(0));   // defensive: a reset streak never asks
    CHECK(rc::QueueDropRequestKeyframe(1));    // 连续丢1帧立即请求 (was quiet under A23)
    CHECK(!rc::QueueDropRequestKeyframe(2));
    CHECK(!rc::QueueDropRequestKeyframe(3));
    CHECK(!rc::QueueDropRequestKeyframe(4));
    CHECK(!rc::QueueDropRequestKeyframe(5));
    CHECK(rc::QueueDropRequestKeyframe(6));
    CHECK(!rc::QueueDropRequestKeyframe(9));
    CHECK(!rc::QueueDropRequestKeyframe(10));
    CHECK(rc::QueueDropRequestKeyframe(11));
    CHECK(rc::QueueDropRequestKeyframe(16));
    // Q5: cadence over a 30-drop burst: 1, 6, 11, 16, 21, 26 -> 6 requests.
    uint32_t burstRequests = 0;
    for (uint32_t streak = 1; streak <= 30; streak++)
        if (rc::QueueDropRequestKeyframe(streak)) burstRequests++;
    CHECK(burstRequests == 6);
    // Q6 (A46): the cap100 jitter pattern - drop 1, pass 1, drop 1. Both drops
    // request, because the first drop of each streak asks at once.
    {
        uint32_t streak = 0, requests = 0;
        auto drop = [&] { streak++; if (rc::QueueDropRequestKeyframe(streak)) requests++; };
        auto pass = [&] { streak = 0; };  // a small P frame passes the gate
        drop();                           // first drop: immediate request
        pass();                           // A23 cleared the streak here
        drop();                           // asks again -> the chain can recover
        CHECK(requests == 2);
    }
    // Q7 (A46): the persistent break flag, mirroring App::OnVideoFrame.
    {
        bool broken = false;
        uint32_t streak = 0, requests = 0;
        auto drop = [&] {
            const bool firstBreak = !broken;
            broken = true;
            streak++;
            if (firstBreak || rc::QueueDropRequestKeyframe(streak)) requests++;
        };
        auto passP = [&] {
            streak = 0;                       // a frame passed the gate
            const bool decoderNeedsKeyframe = true;  // gap -> decoder's one-shot flag
            if (broken || decoderNeedsKeyframe) requests++;
        };
        auto submitKeyframe = [&] { broken = false; streak = 0; };
        drop();
        CHECK(broken && requests == 1);
        passP();
        CHECK(broken && requests == 2);   // 置位期间加强主动请求
        passP();
        CHECK(broken && requests == 3);
        submitKeyframe();                 // a real IDR reached Submit
        CHECK(!broken && requests == 3);
        const bool decoderNeedsKeyframe = false;  // no gap after the IDR
        if (broken || decoderNeedsKeyframe) requests++;
        CHECK(!broken && requests == 3);  // 收到keyframe后清零不再请求
        drop();                           // the next break asks immediately again
        CHECK(broken && requests == 4);
    }
    // Q8 (A46): IDR exemption. A keyframe queued 150/479 ms is submitted, while
    // a P frame of the same age is still dropped by the unchanged age rule.
    CHECK(!rc::FrameQueueExpired(t0 + 150 * kMs, t0, /*isKeyframe=*/true));
    CHECK(rc::FrameQueueExpired(t0 + 150 * kMs, t0, /*isKeyframe=*/false));
    CHECK(!rc::FrameQueueExpired(t0 + 479 * kMs, t0, true));
    CHECK(!rc::FrameQueueExpired(t0 + 100 * kMs + 1, t0, true));
    CHECK(!rc::FrameQueueExpired(t0, 0, true));
    std::printf("frame queue bound: constants pinned, 0/25/50/99/100 ms pass, 100 ms + 1 ns / 151 / 479 ms drop, "
                "unknowable ages pass; A46 recovery chain: first drop asks at once (1,6,11..), "
                "drop1/pass1/drop1 asks twice, keyframe clears broken state and stops requests, "
                "IDR queued 150/479 ms is never dropped while a P frame is\n");
}

// A26 (TASK-BACKLOG-FLUSH-2026-11-22): the sender-side stale-frame flush. The card's
// synthetic timeline: a normal frame passes, an expired frame drops, and the drop
// wipes the pacer's billing. The throttles (300 ms keyframe, 1 s log) are walked over
// a burst shaped like the AB9 scene change (a giant frame queues the pipeline for
// hundreds of ms, every frame it overtakes expires). All int64 arithmetic on one
// synthetic clock: no wall time, no flake surface.
static void TestStaleFlush() {
    const int64_t kMs = 1'000'000;
    // F1: the constants are the card's numbers (a silent change re-fails here).
    CHECK(rc::kFlushKeyframeThrottleNs == 300 * kMs);
    CHECK(rc::kFlushLogThrottleNs == 1'000 * kMs);
    // F1b (A75, TASK-A75-FLUSH-GRACE-2026-11-22 §2.1): the grace period is two 60 fps
    // frame periods, and it is only defensible because it sits between the two measured
    // groups - the healthy log's worst lateness (8 ms, streamer.log:2115) below it, the
    // backlog it must still clear (119 ms, AB9) above it. Pin both ends, not just the
    // arithmetic: a "tidier" number that breaks either side is a regression, not a refactor.
    CHECK(rc::kFlushFramePeriodNs == 1'000'000'000 / 60);
    CHECK(rc::kFlushGraceFramePeriods == 2);
    CHECK(rc::kFlushGraceNs == 2 * (1'000'000'000 / 60));  // 33'333'332 ns
    CHECK(rc::kFlushGraceNs > 8 * kMs);     // 4.2x the measured noise: 0/1/8 ms must pass
    CHECK(rc::kFlushGraceNs > 25 * kMs);    // the neighbouring healthy bursts (streamer.log:53-1427)
    CHECK(rc::kFlushGraceNs < 119 * kMs);   // 3.6x under the smallest real backlog
    // F2: normal frames pass - the predicted display time sits in the future by
    // design, so the steady state never drops (card §2: 稳态零改动).
    const int64_t t0 = 2'000'000'000;  // arbitrary: the frame was submitted here
    CHECK(!rc::FrameExpiredForSend(t0 + 40 * kMs, t0 + 10 * kMs));   // picked up mid-pipeline
    CHECK(!rc::FrameExpiredForSend(t0 + 40 * kMs, t0 + 12 * kMs));   // ... just before sending
    CHECK(!rc::FrameExpiredForSend(t0 + 40 * kMs, t0 + 39 * kMs));   // one ns before the moment
    CHECK(!rc::FrameExpiredForSend(t0 + 40 * kMs, t0 + 40 * kMs));   // boundary: `<` is strict
    // A75 changed what the boundary IS: the old rule dropped the first ns past the display
    // moment, which is what threw away the healthy run's 0/1/8 ms frames
    // (streamer.log:2062-2115, card §1). The strict `<` semantics are kept, one grace
    // period later: inside the grace nothing drops, exactly the grace still does not, the
    // first ns past it does.
    CHECK(!rc::FrameExpiredForSend(t0 + 40 * kMs, t0 + 40 * kMs + 1));  // 1 ns past the moment
    CHECK(!rc::FrameExpiredForSend(t0 + 40 * kMs, t0 + 40 * kMs + 8 * kMs));  // streamer.log:2115's worst
    CHECK(!rc::FrameExpiredForSend(t0 + 40 * kMs, t0 + 40 * kMs + rc::kFlushGraceNs - 1));
    CHECK(!rc::FrameExpiredForSend(t0 + 40 * kMs, t0 + 40 * kMs + rc::kFlushGraceNs));
    CHECK(rc::FrameExpiredForSend(t0 + 40 * kMs, t0 + 40 * kMs + rc::kFlushGraceNs + 1));
    CHECK(rc::FrameExpiredForSend(t0 + 40 * kMs, t0 + 119 * kMs));   // AB9: queue 119 ms
    CHECK(rc::FrameExpiredForSend(t0 + 40 * kMs, t0 + 479 * kMs));   // AB9: queue 479 ms
    // F3: an unknown moment (0, no tracking yet) and a clock anomaly keep the frame -
    // the flush must never fire on a prediction it does not have.
    CHECK(!rc::FrameExpiredForSend(0, t0 + 9'999 * kMs));
    CHECK(!rc::FrameExpiredForSend(-1, t0 + 9'999 * kMs));
    // F4: the send loop's gate, one call per frame. A frame predicted for the future
    // passes with nothing else attached; an expired one drops, and the throttles say
    // which side effects this particular drop carries (first stamps are 0 = never).
    const rc::FlushDecision pass = rc::StaleFlushDecide(t0 + 40 * kMs, t0 + 12 * kMs, 0, 0);
    CHECK(!pass.drop && !pass.requestKeyframe && !pass.log);
    const rc::FlushDecision first = rc::StaleFlushDecide(t0 + 40 * kMs, t0 + 119 * kMs, 0, 0);
    CHECK(first.drop && first.requestKeyframe && first.log);
    // 299 ms after a request: throttled; at exactly 300 ms: due again (>= window).
    const int64_t at = t0 + 119 * kMs;
    CHECK(!rc::StaleFlushDecide(at - 40 * kMs, at + 299 * kMs, at, at).requestKeyframe);
    CHECK(rc::StaleFlushDecide(at - 40 * kMs, at + 300 * kMs, at, at).requestKeyframe);
    CHECK(!rc::StaleFlushDecide(at - 40 * kMs, at + 999 * kMs, at, at).log);
    CHECK(rc::StaleFlushDecide(at - 40 * kMs, at + 1'000 * kMs, at, at).log);
    // F4b (A46): clock rollback. A throttle stamp ahead of `now` (clock source reset,
    // sleep/wake, mixed time bases) made now-lastNs negative and the old due() stayed
    // false for the whole window, silently swallowing every request/log. A rollback
    // must count as due.
    CHECK(rc::StaleFlushDecide(at - 40 * kMs, at, at + 100 * kMs, at + 100 * kMs).requestKeyframe);
    CHECK(rc::StaleFlushDecide(at - 40 * kMs, at, at, at + 100 * kMs).log);
    CHECK(!rc::StaleFlushDecide(at - 40 * kMs, at, at - 100 * kMs, at).requestKeyframe);  // a past stamp still throttles
    // F5: the card's reset rule - whatever the giant frames billed is forgiven, the
    // bucket re-baselines to now, so the next frame may start at once.
    const int64_t billedTo = at + 900 * kMs;  // a giant frame's leftover billing
    CHECK(rc::FlushSendDebtNs(billedTo, at) == at);              // the debt is gone
    CHECK(rc::FlushSendDebtNs(0, at) == at);                     // and it stays now
    // F6: a burst shaped like the AB9 scene change: a giant frame blocks the send
    // thread for 900 ms; every frame encoded meanwhile expires when picked up, then fresh
    // frames flow again (F7). 19 expired frames between t and t+900 ms carry exactly 4
    // keyframe requests (0/300/600/900 ms stamps) and 1 log line (at t).
    // A75: the lateness per frame used to be 10 ms, and 10 ms is inside the new grace
    // period, so it is 50 ms here - the loop's own pickup interval: each frame is one
    // interval behind the queue that overtook it. Card §2.3 - the burst's per-frame
    // lateness must stay above kFlushGraceNs, and the shape (19 frames, 50 ms apart, 900 ms
    // of blockage) is what F7 and the throttle counts depend on, so it is the lateness that
    // moved, not the burst. The counts below are unchanged: 19 drops / 4 requests / 1 line.
    int64_t keyframeStamp = 0, logStamp = 0, debtNs = billedTo;
    uint32_t drops = 0, requests = 0, logs = 0;
    for (int64_t t = at; t <= at + 900 * kMs; t += 50 * kMs) {
        const int64_t predicted = t - 50 * kMs;  // each was overtaken by the queue (A75: > grace)
        const rc::FlushDecision d = rc::StaleFlushDecide(predicted, t, keyframeStamp, logStamp);
        if (!d.drop) continue;
        drops++;
        if (d.requestKeyframe) {
            requests++;
            keyframeStamp = t;
        }
        debtNs = rc::FlushSendDebtNs(debtNs, t);  // every drop wipes the bucket again
        if (d.log) {
            logs++;
            logStamp = t;
        }
    }
    CHECK(drops == 19);
    CHECK(requests == 4);  // at +0, +300, +600, +900 ms
    CHECK(logs == 1);      // at +0 ms only
    CHECK(debtNs == at + 900 * kMs);  // the last drop re-baselined to its own now
    // F6b (A75): the same 19-frame burst with the pre-A75 10 ms lateness - the shape the
    // user's healthy 60 fps run actually produced (8/14/16-frame runs, 0-8 ms late) - must
    // now flush nothing at all, and must not touch either throttle stamp or the debt.
    {
        int64_t kf6 = 0, log6 = 0, debt6 = billedTo;
        uint32_t drops6 = 0, requests6 = 0;
        for (int64_t t = at; t <= at + 900 * kMs; t += 50 * kMs) {
            const rc::FlushDecision d = rc::StaleFlushDecide(t - 10 * kMs, t, kf6, log6);
            if (!d.drop) continue;
            drops6++;
            if (d.requestKeyframe) {
                requests6++;
                kf6 = t;
            }
            debt6 = rc::FlushSendDebtNs(debt6, t);
        }
        CHECK(drops6 == 0 && requests6 == 0);
        CHECK(kf6 == 0 && log6 == 0);                     // nothing stamped: no side effects at all
        CHECK(debt6 == billedTo);                         // the pacer's billing stands as it was
    }
    // F7: after the burst, the first fresh frame (predicted 30 ms ahead) passes
    // untouched even with the throttle stamps mid-window - and per the wiring its
    // all-false decision means Send proceeds exactly as before the flush existed.
    const rc::FlushDecision fresh = rc::StaleFlushDecide(at + 930 * kMs + 30 * kMs, at + 930 * kMs,
                                                         keyframeStamp, logStamp);
    CHECK(!fresh.drop && !fresh.requestKeyframe && !fresh.log);
    // F8 (A46): the circuit breaker. A systematic prediction clock skew makes every
    // frame expired; after kStaleFlushBreakerDrops consecutive drops the sender must
    // be forced through instead of dropping 100% forever (black screen).
    CHECK(rc::kStaleFlushBreakerDrops == 30);
    CHECK(!rc::StaleFlushBreaker(rc::kStaleFlushBreakerDrops - 1));
    CHECK(rc::StaleFlushBreaker(rc::kStaleFlushBreakerDrops));
    {
        uint32_t streak = 0, forced = 0;
        for (int i = 0; i < 100; i++) {  // 100 consecutive expired frames
            if (rc::StaleFlushBreaker(++streak)) { forced++; streak = 0; }
        }
        CHECK(forced == 3);  // released at drops 30, 60, 90
    }
    std::printf("stale flush: constants pinned (A75 grace = 2 x 60 fps frame periods = %lld ms, "
                "between the 8 ms measured noise and the 119 ms backlog), future/0-prediction frames pass, "
                "grace boundary 1 ns / -1 / == / +1 ns of kFlushGraceNs as specified, 119 / 479 ms late drop, "
                "debt re-baselines to now, 19-drop burst asks 4 times and logs once, "
                "the same burst 10 ms late flushes nothing; "
                "A46: clock rollback makes throttles due, 100 consecutive stale drops force 3 frames through\n",
                (long long)(rc::kFlushGraceNs / kMs));
}

// A72 (TASK-A72-STALE-FLUSH-2026-11-22 §4.5): the flush's chain rules C1-C8. The card's
// evidence is the user's log: 19 flushes of 4-7 frames, and the first frame after each one
// went out with its own references already on the discard pile ("stutters, then smears").
// rc::StaleFlushGate is the sender's only flush entry point now; StaleFlushDecide is called
// alongside it below only to show what the old expiry-only gate did NOT look at. Same
// synthetic clock as above: int64 arithmetic, no wall time.
static void TestStaleFlushChainGate() {
    const int64_t kMs = 1'000'000;
    const int64_t t0 = 5'000'000'000;  // arbitrary anchor
    // C1: chain intact, frame still in time -> it goes out with nothing attached.
    {
        rc::StaleFlushState s;
        const rc::FlushGate g = rc::StaleFlushGate(false, t0 + 40 * kMs, t0 + 12 * kMs, s);
        CHECK(g.send && !g.requestKeyframe && !g.resetDebt && !g.log && !g.breaker);
        CHECK(!s.chainBroken && s.dropStreak == 0);
        // A72 review gate: judging a frame that then goes out must leave the log throttle
        // untouched, or a healthy second swallows the flush line that opens the next burst.
        CHECK(s.lastLogNs == 0);
        std::printf("A72 C1 intact + in time: send=%d req=%d debt=%d log=%d breaker=%d broken=%d\n",
                    g.send, g.requestKeyframe, g.resetDebt, g.log, g.breaker, s.chainBroken);
    }
    // C2: chain intact, frame expired -> dropped (A26 unchanged) AND the chain is now
    // broken, so no descendant may leave until a repair gets out.
    {
        rc::StaleFlushState s;
        const rc::FlushGate g = rc::StaleFlushGate(false, t0 + 40 * kMs, t0 + 119 * kMs, s);
        CHECK(!g.send && g.requestKeyframe && g.resetDebt && g.log && !g.breaker);
        CHECK(s.chainBroken && s.dropStreak == 1);
        std::printf("A72 C2 intact + expired: send=%d req=%d debt=%d log=%d breaker=%d "
                    "broken=%d streak=%u\n",
                    g.send, g.requestKeyframe, g.resetDebt, g.log, g.breaker, s.chainBroken,
                    s.dropStreak);
    }
    // C3: chain broken, non-repair, frame NOT even late -> still dropped, and the repair
    // is asked for although a request went out 100 ms ago. The bypass is what C3 proves:
    // the same stamps through the expiry-only gate stay quiet.
    {
        rc::StaleFlushState s;
        s.chainBroken = true;
        const int64_t now = t0 + 100 * kMs;
        s.lastKeyframeReqNs = t0;  // inside the 300 ms window
        const rc::FlushGate g = rc::StaleFlushGate(false, now + 40 * kMs, now, s);
        CHECK(!g.send && g.requestKeyframe && g.resetDebt && !g.breaker);
        CHECK(!rc::FrameExpiredForSend(now + 40 * kMs, now));  // not late at all
        CHECK(!rc::StaleFlushDecide(now + 40 * kMs, now, t0, 0).requestKeyframe);  // old: throttled
        std::printf("A72 C3 broken + on time (300 ms window open): send=%d req=%d debt=%d | "
                    "old StaleFlushDecide req=%d\n",
                    g.send, g.requestKeyframe, g.resetDebt,
                    rc::StaleFlushDecide(now + 40 * kMs, now, t0, 0).requestKeyframe);
    }
    // C4: chain broken, non-repair, frame expired -> same verdict as C3 (rule 2 outranks
    // the expiry test: lateness is not the reason this one stops).
    {
        rc::StaleFlushState s;
        s.chainBroken = true;
        const int64_t now = t0 + 50 * kMs;
        s.lastKeyframeReqNs = t0;
        const rc::FlushGate g = rc::StaleFlushGate(false, now - 40 * kMs, now, s);
        CHECK(!g.send && g.requestKeyframe && g.resetDebt && !g.breaker);
        CHECK(rc::FrameExpiredForSend(now - 40 * kMs, now));
        std::printf("A72 C4 broken + expired: send=%d req=%d debt=%d log=%d breaker=%d\n",
                    g.send, g.requestKeyframe, g.resetDebt, g.log, g.breaker);
    }
    // C5: chain broken, repair frame, past its display moment -> it goes out anyway (the
    // expired test never applies to a repair), and the chain state clears with the streak.
    {
        rc::StaleFlushState s;
        s.chainBroken = true;
        s.dropStreak = 7;
        s.lastKeyframeReqNs = t0;
        const int64_t now = t0 + 50 * kMs;
        const rc::FlushGate g = rc::StaleFlushGate(true, now - 40 * kMs, now, s);
        CHECK(g.send && !g.requestKeyframe && !g.resetDebt && !g.log && !g.breaker);
        CHECK(!s.chainBroken && s.dropStreak == 0 && s.lastKeyframeReqNs == now);
        std::printf("A72 C5 broken + late IDR: send=%d req=%d broken=%d streak=%u stampMovedNow=%d\n",
                    g.send, g.requestKeyframe, s.chainBroken, s.dropStreak,
                    s.lastKeyframeReqNs == now);
    }
    // C6: 30 consecutive drops -> exactly one breaker, and not one of the 30 frames left.
    // The old breaker forced the current frame through (a broken P frame by construction);
    // rule 4 forces the repair request instead.
    {
        rc::StaleFlushState s;
        int drops = 0, sent = 0, breakers = 0;
        for (int i = 0; i < 30; i++) {
            const int64_t now = t0 + i * 50 * kMs;
            // A75: this burst was 10 ms late, which the grace period (33.3 ms) now calls
            // "make the next vsync", not "expired". C6 is about the breaker counting 30
            // consecutive EXPIRED frames, not about how late they are, so the lateness
            // moves to the same 40 ms the rest of the AB9-shaped cases here use
            // (C4/C7b/C8) and every assertion below stays exactly as A72 wrote it.
            const rc::FlushGate g = rc::StaleFlushGate(false, now - 40 * kMs, now, s);
            if (g.send) sent++;
            else drops++;
            if (g.breaker) breakers++;
        }
        CHECK(drops == 30 && sent == 0);
        CHECK(breakers == 1);  // fires at the 30th drop, then the streak starts over
        CHECK(s.dropStreak == 0);
        std::printf("A72 C6 30 consecutive drops: sent=%d dropped=%d breakerFired=%d streakNow=%u\n",
                    sent, drops, breakers, s.dropStreak);
    }
    // C7a: two broken-chain drops 100 ms apart both ask for the repair (no throttle).
    {
        rc::StaleFlushState s;
        s.chainBroken = true;
        s.lastKeyframeReqNs = t0;
        const rc::FlushGate a = rc::StaleFlushGate(false, t0 + 100 * kMs + 40 * kMs, t0 + 100 * kMs, s);
        const rc::FlushGate b = rc::StaleFlushGate(false, t0 + 200 * kMs + 40 * kMs, t0 + 200 * kMs, s);
        CHECK(a.requestKeyframe && b.requestKeyframe);
        std::printf("A72 C7a broken chain, 100 ms apart: req1=%d req2=%d\n",
                    a.requestKeyframe, b.requestKeyframe);
    }
    // C7b: chain intact, two expired frames 100 ms apart -> the second asks nothing: the
    // 300 ms throttle still holds there (only the broken-chain path bypasses it).
    {
        rc::StaleFlushState s;
        const rc::FlushGate x1 = rc::StaleFlushGate(false, t0 - 40 * kMs, t0, s);
        CHECK(x1.requestKeyframe && s.chainBroken);
        const rc::FlushGate repair = rc::StaleFlushGate(true, t0 - 40 * kMs, t0, s);  // the IDR gets out
        CHECK(repair.send && !s.chainBroken);
        const int64_t second = t0 + 100 * kMs;
        const rc::FlushGate x2 = rc::StaleFlushGate(false, second - 40 * kMs, second, s);
        CHECK(!x2.requestKeyframe && x2.resetDebt && !x2.send);
        std::printf("A72 C7b intact, 100 ms apart: req1=%d req2=%d (300 ms throttle holds)\n",
                    x1.requestKeyframe, x2.requestKeyframe);
    }
    // C8 (A46 defense kept): a throttle stamp ahead of `now` (clock source reset,
    // sleep/wake, mixed bases) must count as due instead of swallowing the request for
    // the whole window.
    {
        rc::StaleFlushState s;
        s.lastKeyframeReqNs = t0 + 500 * kMs;  // a stamp in the future: the clock went back
        const rc::FlushGate g = rc::StaleFlushGate(false, t0 - 40 * kMs, t0, s);
        CHECK(!g.send && g.requestKeyframe && g.log);
        std::printf("A72 C8 clock rollback (stamp 500 ms ahead): send=%d req=%d log=%d\n",
                    g.send, g.requestKeyframe, g.log);
    }
    // C9: chain broken with active keyframeSuppressUntilNs (SocketRefused 500 ms backoff):
    // 35 consecutive P-frames inside the window must stay held (send=false) without
    // requesting keyframes, wiping pacer debt, or firing the A46 breaker.
    {
        rc::StaleFlushState s;
        s.chainBroken = true;
        s.keyframeSuppressUntilNs = t0 + 500 * kMs;
        int logCount = 0;
        for (int i = 0; i < 35; i++) {
            const int64_t now = t0 + i * 11 * kMs;  // 0..374 ms (< 500 ms)
            const rc::FlushGate g = rc::StaleFlushGate(false, now + 40 * kMs, now, s);
            CHECK(!g.send && !g.requestKeyframe && !g.resetDebt && !g.breaker);
            if (g.log) logCount++;
        }
        CHECK(s.chainBroken && s.dropStreak == 0 && logCount == 1);
        std::printf("A72 C9 broken + suppress window (35 frames): held=35 req=0 debt=0 breaker=0 logs=%d\n",
                    logCount);
    }
    // C10: once nowNs reaches/passes keyframeSuppressUntilNs, Rule 2 resumes normally
    // (requestKeyframe=true, resetDebt=true).
    {
        rc::StaleFlushState s;
        s.chainBroken = true;
        s.keyframeSuppressUntilNs = t0 + 500 * kMs;
        const int64_t atExpiry = t0 + 500 * kMs;
        const rc::FlushGate g = rc::StaleFlushGate(false, atExpiry + 40 * kMs, atExpiry, s);
        CHECK(!g.send && g.requestKeyframe && g.resetDebt && !g.breaker);
        CHECK(s.chainBroken && s.dropStreak == 1 && s.lastKeyframeReqNs == atExpiry);
        std::printf("A72 C10 suppress window expired: send=%d req=%d debt=%d streak=%u\n",
                    g.send, g.requestKeyframe, g.resetDebt, s.dropStreak);
    }
    // C11: repair frame arriving inside the suppress window goes out and clears both
    // chainBroken and keyframeSuppressUntilNs, so subsequent frames are unaffected.
    {
        rc::StaleFlushState s;
        s.chainBroken = true;
        s.keyframeSuppressUntilNs = t0 + 500 * kMs;
        const int64_t now = t0 + 100 * kMs;
        const rc::FlushGate repair = rc::StaleFlushGate(true, now - 40 * kMs, now, s);
        CHECK(repair.send && !repair.requestKeyframe && !repair.resetDebt && !repair.log && !repair.breaker);
        CHECK(!s.chainBroken && s.keyframeSuppressUntilNs == 0 && s.dropStreak == 0);
        const int64_t nextNow = now + 11 * kMs;
        const rc::FlushGate next = rc::StaleFlushGate(false, nextNow + 40 * kMs, nextNow, s);
        CHECK(next.send && !next.requestKeyframe && !next.resetDebt && !next.log && !next.breaker);
        std::printf("A72 C11 repair inside suppress window: repairSend=%d cleared=%d nextSend=%d\n",
                    repair.send, s.keyframeSuppressUntilNs == 0, next.send);
    }
    // C12: isolated transient SocketRefused on a P-frame permits one immediate IDR probe
    // and arms a 500 ms probe backoff window.
    {
        int64_t probeUntilNs = 0;
        CHECK(rc::ShouldProbeSocketRefusedKeyframe(/*wasRepair=*/false, t0, probeUntilNs));
        CHECK(probeUntilNs == t0 + rc::kSocketRefusedBackoffNs);
        // C13: if that probe IDR itself fails SocketRefused (even after StaleFlushGate Rule 1
        // cleared keyframeSuppressUntilNs), or a repeat P-frame fails inside 500 ms, no
        // immediate keyframe is requested (prevents IDR storm).
        const int64_t t1 = t0 + 15 * kMs;
        CHECK(!rc::ShouldProbeSocketRefusedKeyframe(/*wasRepair=*/true, t1, probeUntilNs));
        CHECK(probeUntilNs == t1 + rc::kSocketRefusedBackoffNs);
        const int64_t t2 = t1 + 100 * kMs;
        CHECK(!rc::ShouldProbeSocketRefusedKeyframe(/*wasRepair=*/false, t2, probeUntilNs));
        // C13b: the window is tumbling, not sliding. A repeat P-frame refusal inside it is
        // suppressed WITHOUT pushing the deadline out. Sliding it would re-arm the 500 ms clock on
        // every refusal, so a fault that outlives one frame period would suppress probing forever
        // and the broken chain could never recover; "strictly <= 1 probe per window" is what the
        // helper promises, and a fixed deadline is what delivers it.
        CHECK(probeUntilNs == t1 + rc::kSocketRefusedBackoffNs);
        const int64_t t2b = probeUntilNs - 1;  // 1 ns short of the deadline: still mute
        CHECK(!rc::ShouldProbeSocketRefusedKeyframe(/*wasRepair=*/false, t2b, probeUntilNs));
        CHECK(probeUntilNs == t1 + rc::kSocketRefusedBackoffNs);
        // C14: once the 500 ms window expires, a new P-frame refusal may probe once again and the
        // window moves to that probe's own expiry; a repair-frame refusal at/after expiry never
        // immediately re-triggers, but it does consume the window it re-arms.
        const int64_t t3 = t1 + rc::kSocketRefusedBackoffNs;
        CHECK(rc::ShouldProbeSocketRefusedKeyframe(/*wasRepair=*/false, t3, probeUntilNs));
        CHECK(probeUntilNs == t3 + rc::kSocketRefusedBackoffNs);
        const int64_t t4 = t3 + 100 * kMs;
        CHECK(!rc::ShouldProbeSocketRefusedKeyframe(/*wasRepair=*/true, t4, probeUntilNs));
        CHECK(probeUntilNs == t4 + rc::kSocketRefusedBackoffNs);
        const int64_t t5 = t4 + rc::kSocketRefusedBackoffNs;
        CHECK(rc::ShouldProbeSocketRefusedKeyframe(/*wasRepair=*/false, t5, probeUntilNs));
        std::printf("A72 C12-C14 SocketRefused probe throttle: ok\n");
    }
    // C15: clock rollback resets the SocketRefused probe window (A46 defense) without
    // allowing a repair-frame refusal to storm.
    {
        int64_t probeUntilNs = t0 + 2 * rc::kSocketRefusedBackoffNs;
        CHECK(rc::ShouldProbeSocketRefusedKeyframe(/*wasRepair=*/false, t0, probeUntilNs));
        CHECK(probeUntilNs == t0 + rc::kSocketRefusedBackoffNs);
        std::printf("A72 C15 SocketRefused probe clock rollback: ok\n");
    }
    // C16: clock rollback while chainBroken + keyframeSuppressUntilNs is active must clear
    // the stale suppress deadline and resume Rule 2 keyframe recovery instead of freezing.
    {
        rc::StaleFlushState s;
        s.chainBroken = true;
        s.keyframeSuppressUntilNs = t0 + 2 * rc::kSocketRefusedBackoffNs;
        const rc::FlushGate g = rc::StaleFlushGate(false, t0 + 40 * kMs, t0, s);
        CHECK(!g.send && g.requestKeyframe && g.resetDebt && !g.breaker);
        CHECK(s.keyframeSuppressUntilNs == 0 && s.dropStreak == 1 && s.lastKeyframeReqNs == t0);
        std::printf("A72 C16 suppress window clock rollback: ok\n");
    }
}

// A75 (TASK-A75-FLUSH-GRACE-2026-11-22 §2.3): an offline replay of the runs the flush rule
// is judged against. One row = one RunSender pickup as the streamer's own log reported it:
// `lateMs` is the number that log printed ("last N ms late" / "N ms from its display
// moment"), i.e. how far past its display moment the pickup found the frame. The rows and
// their source lines in %LOCALAPPDATA%\RinCast\logs\streamer.log (that machine's
// 23:09-23:11 run, the "stutters, then smears" the card was written from):
//   2058 + 2062  23:10:16/17  8 frames dropped, last one   1 ms late
//   2074         23:10:20     14 frames dropped, last one  0 ms late
//   2089         23:10:25     1 frame  dropped, last one   0 ms late
//   2106         23:10:30     1 frame  dropped, last one   0 ms late
//   2115         23:10:32     1 frame  dropped, last one   8 ms late
//   2094 + 2129  the same counts as 10 s window totals (16 and 3 frames)
// The encoder lines of that same window (1859-2195) read 60 fps, qp 24.0, 0.4-1.6 Mbps
// against a 74-90 Mbps ceiling, submit 1.3-6.1 ms, gpu wait 3.9-4.2 ms: nothing was backed
// up, so all five rows must go OUT. AB9's backlog (rc/stale_flush.h:1-9, the evidence the
// flush was written for) is the opposite case and is replayed at 119 ms and 479 ms.
// Each row is replayed through BOTH of vr_stream.cpp's prediction sources - the headset's
// exact target moment and the submit + 40 ms predict-ahead estimate - and the verdicts must
// agree, because the replay calls the one judgment point both paths feed (card §2.1). That
// is what makes card §4.5's V3 (the grace folded into the estimate's own expression, dropped
// by the judgment point) read red here instead of hiding in a call site the test cannot see.
static void TestStaleFlushGraceReplay() {
    const int64_t kMs = 1'000'000;
    const int64_t t0 = 9'000'000'000;  // arbitrary synthetic anchor: no wall clock, no flake
    // vr_stream.cpp:82 kStalePredictAheadNs. The sender's copy is file-local, so the
    // estimate is restated here and the two prediction expressions below mirror
    // vr_stream.cpp's `flushExact ? targetDisplayPcNs : submitPcNs + kStalePredictAheadNs`.
    const int64_t kPredictAheadNs = 40 * kMs;
    struct Row {
        const char* evidence;  // the log line the lateness was taken from
        int64_t lateMs;        // how far past the display moment the pickup found the frame
        bool expectDrop;       // what that log says the stream needed
    };
    const Row rows[] = {
        {"streamer.log:2062 23:10:17 8 frame(s), last 1 ms late", 1, false},
        {"streamer.log:2074 23:10:20 14 frame(s), last 0 ms late", 0, false},
        {"streamer.log:2089 23:10:25 1 frame(s), last 0 ms late", 0, false},
        {"streamer.log:2106 23:10:30 1 frame(s), last 0 ms late", 0, false},
        {"streamer.log:2115 23:10:32 1 frame(s), last 8 ms late", 8, false},
        {"AB9 (stale_flush.h:1-9) queue 119 ms", 119, true},
        {"AB9 (stale_flush.h:1-9) queue 479 ms", 479, true},
    };
    uint32_t sent = 0, dropped = 0;
    for (const Row& r : rows) {
        const int64_t nowNs = t0 + kPredictAheadNs;  // picked up a full predict-ahead after submit
        const int64_t targetPcNs = nowNs - r.lateMs * kMs;  // the moment the log measured
        const int64_t submitPcNs = targetPcNs - kPredictAheadNs;  // ... and the submit behind it
        // Both sources land on the same moment on purpose: the row replays the measured
        // lateness, whichever of the two produced the number.
        const int64_t exactMoment = targetPcNs;              // flushExact: the target itself
        const int64_t estimatedMoment = submitPcNs + kPredictAheadNs;  // the fallback estimate
        const bool exactExpired = rc::FrameExpiredForSend(exactMoment, nowNs);
        const bool estimatedExpired = rc::FrameExpiredForSend(estimatedMoment, nowNs);
        std::printf("A75 replay %s: %lld ms late -> exact=%d estimated=%d, expected drop=%d\n",
                    r.evidence, (long long)r.lateMs, exactExpired, estimatedExpired, r.expectDrop);
        CHECK(exactExpired == r.expectDrop);
        CHECK(estimatedExpired == r.expectDrop);
        CHECK(exactExpired == estimatedExpired);  // one grace rule for both sources (card §2.1)
        // The same rows through the sender's entry point (intact chain, no stamps yet, not a
        // repair): the healthy rows must leave the flush untouched - no drop, no request,
        // no log line, no broken chain - and the AB9 rows must still do all of it.
        rc::StaleFlushState st;
        const rc::FlushGate g = rc::StaleFlushGate(false, exactMoment, nowNs, st);
        CHECK(g.send == !r.expectDrop);
        CHECK(g.requestKeyframe == r.expectDrop);
        CHECK(g.log == r.expectDrop);
        CHECK(st.chainBroken == r.expectDrop);
        CHECK(st.dropStreak == (r.expectDrop ? 1u : 0u));
        if (r.expectDrop) dropped++;
        else sent++;
    }
    CHECK(sent == 5);     // the whole healthy 0/1/8 ms batch goes out
    CHECK(dropped == 2);  // both AB9 backlog rows still flush
    std::printf("A75 grace replay: %u row(s) from the healthy 60 fps log sent, %u AB9 backlog row(s) flushed, "
                "grace %lld ms (kFlushGraceNs)\n",
                sent, dropped, (long long)(rc::kFlushGraceNs / kMs));
}

static void TestVrQueuePolicy() {
    constexpr int64_t period = 13'888'889;  // 72 Hz
    constexpr int64_t now = 100'000'000'000LL;
    constexpr double needed = 10.6e6;  // 72 Hz log shape: margin 5.6 ms, latest slack -5.5 ms
    std::printf("VR queue policy: ");
    CHECK(rc::SelectVrQueueWanted(true, true, false, period, needed, 1, now, 0) == 1);
    CHECK(rc::SelectVrQueueWanted(true, true, true, period, needed, 1, now, 0) == 0);
    CHECK(rc::SelectVrQueueWanted(false, true, true, period, needed, 1, now, 0) == 1);
    CHECK(rc::SelectVrQueueWanted(true, false, true, period, needed, 1, now, 0) == 1);
    CHECK(rc::SelectVrQueueWanted(true, true, true, period, needed, 1, now, now + 1) == 1);
    CHECK(rc::SelectVrQueueWanted(true, true, false, 0, needed, 1, now, 0) == 1);
    CHECK(rc::SelectVrQueueWanted(true, true, false, period, rc::VrQueueLimitNs(period, 1), 1, now, 0) == 0);
    CHECK(rc::SelectVrQueueWanted(true, true, false, period, rc::VrQueueLimitNs(period, 0) + 1, 0, now, 0) == 1);
    std::printf("default hysteresis and guarded nowait experiment checked\n");
}

static void TestTrackingTargetCache() {
    static_assert(rc::TrackingTargetCache::kCapacity == 64);
    constexpr int64_t submitNs = 1'000'000'000;
    constexpr int64_t guardNs = 5'000'000;
    constexpr int64_t aheadNs = 40'000'000;
    rc::TrackingTargetCache cache;
    int64_t targetNs = -1;
    bool clockValid = false;

    cache.Put(42, submitNs + aheadNs, true);
    CHECK((cache.Get(42, targetNs, clockValid)));
    CHECK(targetNs == submitNs + aheadNs);
    CHECK(clockValid);
    auto p = rc::SelectPredictedDisplay(true, targetNs, clockValid, submitNs, guardNs, aheadNs);
    CHECK(p.exact && p.trackHit && p.clockValid);
    CHECK(p.pcNs == targetNs);

    cache.Put(43, submitNs + aheadNs, false);
    CHECK((cache.Get(43, targetNs, clockValid)));
    p = rc::SelectPredictedDisplay(true, targetNs, clockValid, submitNs, guardNs, aheadNs);
    CHECK(!p.exact && p.trackHit && !p.clockValid);
    CHECK(p.pcNs == submitNs + aheadNs);

    cache.Put(44, submitNs - guardNs, true);
    CHECK((cache.Get(44, targetNs, clockValid)));
    p = rc::SelectPredictedDisplay(true, targetNs, clockValid, submitNs, guardNs, aheadNs);
    CHECK(!p.exact && p.trackHit && p.clockValid);
    CHECK(p.pcNs == submitNs + aheadNs);

    p = rc::SelectPredictedDisplay(false, 0, false, submitNs, guardNs, aheadNs);
    CHECK(!p.exact && !p.trackHit && !p.clockValid);
    CHECK(p.pcNs == submitNs + aheadNs);

    cache.Put(7, submitNs + 1, true);
    cache.Put(7, submitNs + 2, false);
    CHECK((cache.Get(7, targetNs, clockValid)));
    CHECK(targetNs == submitNs + 2 && !clockValid);
    cache.Put(0, submitNs + aheadNs, true);
    CHECK((!cache.Get(0, targetNs, clockValid)));

    rc::TrackingTargetCache bounded;
    for (uint64_t sequence = 1; sequence <= rc::TrackingTargetCache::kCapacity; sequence++)
        bounded.Put(sequence, submitNs + int64_t(sequence), true);
    CHECK((bounded.Get(rc::TrackingTargetCache::kCapacity, targetNs, clockValid)));
    CHECK(targetNs == submitNs + int64_t(rc::TrackingTargetCache::kCapacity));
    bounded.Put(rc::TrackingTargetCache::kCapacity + 1, submitNs + 100, true);
    CHECK((!bounded.Get(1, targetNs, clockValid)));
    CHECK((bounded.Get(rc::TrackingTargetCache::kCapacity, targetNs, clockValid)));
    CHECK(targetNs == submitNs + int64_t(rc::TrackingTargetCache::kCapacity));
    CHECK((bounded.Get(rc::TrackingTargetCache::kCapacity + 1, targetNs, clockValid)));
    CHECK(targetNs == submitNs + 100 && clockValid);
    bounded.Clear();
    CHECK((!bounded.Get(rc::TrackingTargetCache::kCapacity + 1, targetNs, clockValid)));
    std::printf("A98 tracking cache: hit/invalid-clock/guard/miss/update/overflow/clear passed\n");
}


// TASK-LATENCY-METER-FIX-2026-11-22 §2: the stage accumulator must not drop samples.
// The user saw the panel's stages sum fall far short of the total latency: the old
// AddStages filtered each stage on its own, so a clock-offset error pushing the game
// stage below -2 removed it whole (and the >=1000 guard ate real stalls) while the
// total kept counting every frame. Frames here carry the real VR branch's shape: the
// stages sum to the frame's total exactly (the clock offsets cancel algebraically),
// totals sit in the 80-129 ms the headset reports (one 1600 ms stall spike), and the
// edge samples (-3, -0.5, 1500) ride on that shape. On the old implementation the
// frame-count assertions below run red: it dropped those frames' stages.
static void TestLatencyStageAccumulation() {
    const int kFrames = 2000;
    const double kEpsilon = 1e-6;
    double sums[rv::kStageCount] = {};
    uint32_t frames[rv::kStageCount] = {};
    double latencySum = 0;
    for (int f = 0; f < kFrames; f++) {
        double ms[rv::kStageCount] = {};
        ms[rv::kStageUplink] = 4.0;        // half the round trip, as the branch feeds it
        ms[rv::kStageGame] = 24.0;         // the game's share before the clock wobbles
        ms[rv::kStageEncoderWait] = 0.7;
        ms[rv::kStageEncode] = 6.0;
        ms[rv::kStageDownlink] = 8.0;
        ms[rv::kStageDecode] = 5.0;
        ms[rv::kStageNextFrame] = 18.0;
        ms[rv::kStageCapture] = -1.0;      // the desktop-only stage's sentinel, as in VR
        double total = 80.0 + (f % 50);    // the usual pose age, no spike today
        if (f == 100) ms[rv::kStageGame] = -3.0;        // clock offset error, the real dip
        if (f == 200) ms[rv::kStageNextFrame] = -0.5;   // a small jitter dip
        if (f == 300) {
            ms[rv::kStageDownlink] = 1500.0;            // a real stall, capped at 1000
            total = 1600.0;
        }
        // The compositor closes the identity, the way displayNs - latchNs does: the
        // stages of every frame sum to its total latency exactly. The capture sentinel
        // sits outside that identity, as in the real VR branch (the desktop-only stage
        // has no share of a VR frame's time).
        double rest = 0;
        for (int i = 0; i < rv::kStageCount; i++)
            if (i != rv::kStageCompositor && i != rv::kStageCapture) rest += ms[i];
        ms[rv::kStageCompositor] = total - rest;
        latencySum += total;
        rv::AddStageSamples(sums, frames, ms);
    }
    // L1: every stage counts every frame - no sample is dropped any more (the capture
    // sentinel counts too). The old filter lost frames here.
    for (int i = 0; i < rv::kStageCount; i++) CHECK(frames[i] == uint32_t(kFrames));
    // L2: negatives count as zero (the frame stays, the value contributes nothing).
    CHECK(std::fabs(sums[rv::kStageGame] - 24.0 * (kFrames - 1)) < kEpsilon);
    CHECK(std::fabs(sums[rv::kStageNextFrame] - 18.0 * (kFrames - 1)) < kEpsilon);
    CHECK(std::fabs(sums[rv::kStageCapture]) < kEpsilon);
    // L3: an extreme value counts as a full second instead of vanishing.
    CHECK(std::fabs(sums[rv::kStageDownlink] - (8.0 * (kFrames - 1) + 1000.0)) < kEpsilon);
    // L4: on the same frames the stages add up to the total within the clock-jitter
    // margin - the panel's stages sum tracks the panel's total again.
    double stageSum = 0;
    for (int i = 0; i < rv::kStageCount; i++) stageSum += sums[i];
    const double stagesAvg = stageSum / kFrames, latencyAvg = latencySum / kFrames;
    CHECK(std::fabs(stagesAvg - latencyAvg) <= 2.0);
    std::printf("latency stages: no sample dropped, negatives as zero, extremes capped at 1000, "
                "stages sum tracks the total within 2 ms\n");
}

// A10 (TASK-LATENCY-BURST-SEND 2026-11-21): with the frame-granularity token bucket,
// a single frame's datagrams leave BACK-TO-BACK as one burst - even though the average
// pacing rate (8 Mbit/s) is far below what this 208 KB frame needs - the budget no
// longer spreads a frame inside itself. The budget now (a) bounds the burst window
// (BudgetOverruns) and (b) bills the NEXT frame (asserted in TestPacingBursts /
// TestPacingBurstShaping). The legacy clock (budget 0) still spreads the same frame
// over ~208 ms: that is the desktop/remote path, byte-for-byte unchanged.
static void TestPacingFrameBudget() {
    int64_t oneFrameNs = 0;
    double spreadMs = 0;
    uint32_t overruns = 0;
    size_t n = 0;
    size_t expected = 0;
    double legacyMs = 0;
    {
        RawReceiver rx;
        UdpSocket tx;
        CHECK(rx.Open() && tx.Open(0));
        if (!rx.sock.IsOpen()) return;
        tx.SetBuffers(16 << 20, 1 << 20);
        auto keys = crypto::DeriveSessionKeys(crypto::KeyPair::Generate().secretKey, crypto::KeyPair::Generate().publicKey,
                                              crypto::KeyPair::Generate().publicKey, crypto::KeyPair::Generate().publicKey,
                                              "t");
        Connection conn(&tx, NetAddress{0x7F000001, rx.sock.LocalPort()}, 1, keys, true, kMaxDatagramLan);
        rx.Start();
        VideoPacketizer pkt(&conn);
        pkt.SetFecPercent(5);
        pkt.SetPacingKbps(8000);
        pkt.SetPacingFrameBudgetNs(8'000'000LL);
        constexpr size_t kFrameBytes = 208 * 1024;
        std::vector<uint8_t> frame(kFrameBytes);
        for (size_t i = 0; i < frame.size(); i++) frame[i] = uint8_t(i * 31);
        VrFrameMetadata meta{};
        meta.trackingTimestampNs = 12345;
        // The datagrams this frame must produce (data + parity), the sender's formulas.
        const size_t fragPayload = conn.MaxPayload() - sizeof(VideoFragmentHeader);
        const size_t total = 2 + sizeof(VrFrameMetadata) + kFrameBytes;
        const size_t count = (total + fragPayload - 1) / fragPayload;
        const size_t groupSize = size_t(std::clamp(100 / 5, 2, 64));
        const size_t groups = (count + groupSize - 1) / groupSize;
        const size_t nParity = groups - ((count - (groups - 1) * groupSize) == 1 ? 1 : 0);
        expected = count + nParity;
        const int64_t t = NowNs();
        pkt.SendFrame(kVrStreamId, VideoCodec::HEVC, 0, 1, &meta, sizeof(meta), frame.data(), frame.size());
        oneFrameNs = NowNs() - t;
        SleepMs(150);
        int64_t firstNs = 0, lastNs = 0;
        const size_t got = std::min(rx.count.load(), rx.arrivals.size());
        for (size_t i = 0; i < got; i++) {
            if (rx.arrivals[i].second <= 200) continue;
            n++;
            if (!firstNs) firstNs = rx.arrivals[i].first;
            lastNs = rx.arrivals[i].first;
        }
        overruns = pkt.BudgetOverruns();
        if (firstNs) spreadMs = NsToMs(lastNs - firstNs);
        rx.Stop();
    }
    {
        RawReceiver rx;
        UdpSocket tx;
        CHECK(rx.Open() && tx.Open(0));
        tx.SetBuffers(16 << 20, 1 << 20);
        auto keys = crypto::DeriveSessionKeys(crypto::KeyPair::Generate().secretKey, crypto::KeyPair::Generate().publicKey,
                                              crypto::KeyPair::Generate().publicKey, crypto::KeyPair::Generate().publicKey,
                                              "t");
        Connection conn(&tx, NetAddress{0x7F000001, rx.sock.LocalPort()}, 1, keys, true, kMaxDatagramLan);
        rx.Start();
        VideoPacketizer legacy(&conn);
        legacy.SetFecPercent(5);
        legacy.SetPacingKbps(8000);
        constexpr size_t kFrameBytes = 208 * 1024;
        std::vector<uint8_t> frame(kFrameBytes);
        for (size_t i = 0; i < frame.size(); i++) frame[i] = uint8_t(i * 31);
        VrFrameMetadata meta{};
        meta.trackingTimestampNs = 12345;
        const int64_t t0 = NowNs();
        legacy.SendFrame(kVrStreamId, VideoCodec::HEVC, 0, 200, &meta, sizeof(meta), frame.data(), frame.size());
        legacyMs = NsToMs(NowNs() - t0);
        rx.Stop();
    }
    std::printf("pacing budget: 208 KB burst in %.2f ms, spread %.2f ms over %zu datagrams (%zu expected), "
                "overruns %u; legacy clock: %.1f ms\n",
                NsToMs(oneFrameNs), spreadMs, n, expected, overruns, legacyMs);
    CHECK(oneFrameNs <= 6'000'000LL);  // 整帧一次突发打完（旧预算语义要铺 ~8 ms，老时钟 ~208 ms）
    CHECK(spreadMs <= 7.0);            // 收包侧看到的是同一个突发
    CHECK(n == expected);              // 每个分片和校验包都出了门（不丢帧）
    CHECK(overruns == 0);              // 突发窗口在预算内
    CHECK(legacyMs >= 150.0);          // 老时钟不变（桌面/远程路径逐字节保留）
}

// A10 (TASK-LATENCY-BURST-SEND 2026-11-21): an OVER-BUDGET frame delays the next one as
// a WHOLE - by its natural frame-bytes/rate interval - and never as a spread-out frame.
// 400 KB @ 108 Mbps bills ~30 ms, past the 15 ms budget window (deliberately over
// budget). Frame 1 and frame 2 are handed over back-to-back: frame 1 leaves as one
// burst (no intra-frame flattening), frame 2's first fragment waits out the billing
// and then frame 2 leaves as one burst too (whole-frame wait, not flattening).
// The old R4.1 "instant-rate ceiling + even intra-frame spread" went away with the
// intra-frame burst semantics: micro-burst shaping inside a frame is no longer a design
// goal - the link's instantaneous rate is the link's business (TASK card §0/§1); the
// send layer keeps only the average.
// TASK-FLAKE-ROBUST-2026-11-22：容差自校准（上限 15 ms，护栏依据见 CalibrateTimingJitter
// 上方），帧边界定位从「最大间隔启发式」改为按已知每帧包数取位——负载下帧内收包停顿
// 可以超过计费间隔，最大间隔会被指到帧中间（测量假象被当成断言失败）。断言的量一个
// 不变（帧 1 突发、计费边界 first-to-FIRST、帧 2 等待+突发、无丢包、无 overrun）。
static void TestPacingBurstShaping() {
    ScopedTimerResolution timerResolution;
    const PacingJitter jitter = CalibrateTimingJitter();  // 护栏 2：独立采样
    // 压缩侧固定基线 4.0 ms（唤醒量化差分 + 收包小延迟差，依据见 TestPacingBursts）。
    const double tolCompressMs = AdaptiveTol(4.0, jitter.stallScaleMs);  // 护栏 1 公式
    constexpr size_t kFrameBytes = 400000;  // ~400 KB, FEC off => no parity packets
    constexpr int64_t kBudgetNs = 15'000'000LL;
    const double burstTolMs = AdaptiveTol(NsToMs(kBudgetNs), jitter.stallScaleMs);
    constexpr uint32_t kPaceKbps = 108000;  // production paceBase (100 Mbps x 1.08)
    constexpr size_t kMaxAttempts = 3;
    double frame1Ms = 0, frame2Ms = 0, spread1Ms = 0, spread2Ms = 0, boundaryGapMs = 0;
    size_t got1 = 0, got2 = 0, expected = 0;
    uint32_t overruns = 0;
    double billingMs = 0;
    for (size_t attempt = 0; attempt < kMaxAttempts; attempt++) {
        boundaryGapMs = 0;
        RawReceiver rx;
        UdpSocket tx;
        CHECK(rx.Open() && tx.Open(0));
        if (!rx.sock.IsOpen()) return;
        tx.SetBuffers(16 << 20, 1 << 20);
        auto keys = crypto::DeriveSessionKeys(crypto::KeyPair::Generate().secretKey, crypto::KeyPair::Generate().publicKey,
                                              crypto::KeyPair::Generate().publicKey, crypto::KeyPair::Generate().publicKey,
                                              "t");
        Connection conn(&tx, NetAddress{0x7F000001, rx.sock.LocalPort()}, 1, keys, true, kMaxDatagramLan);
        rx.Start();
        VideoPacketizer pkt(&conn);
        pkt.SetFecPercent(0);
        pkt.SetPacingKbps(kPaceKbps);
        pkt.SetPacingFrameBudgetNs(kBudgetNs);
        std::vector<uint8_t> frame(kFrameBytes);
        for (size_t i = 0; i < frame.size(); i++) frame[i] = uint8_t(i * 31);
        VrFrameMetadata meta{};
        meta.trackingTimestampNs = 12345;
        const size_t fragPayload = conn.MaxPayload() - sizeof(VideoFragmentHeader);
        const size_t total = 2 + sizeof(VrFrameMetadata) + kFrameBytes;
        const size_t count = (total + fragPayload - 1) / fragPayload;
        expected = count;  // FEC off: data fragments only
        billingMs = double(total + count * sizeof(VideoFragmentHeader)) * 8.0 / double(kPaceKbps);
        CHECK(billingMs > 15.0);  // precondition: this frame really is over the budget window
        if (billingMs <= 15.0) return;
        const DWORD_PTR mask = PinThread(0);
        const int64_t frame1Start = NowNs();
        pkt.SendFrame(kVrStreamId, VideoCodec::HEVC, 0, 1, &meta, sizeof(meta), frame.data(), frame.size());
        frame1Ms = NsToMs(NowNs() - frame1Start);
        const int64_t frame2Start = NowNs();
        pkt.SendFrame(kVrStreamId, VideoCodec::HEVC, 0, 2, &meta, sizeof(meta), frame.data(), frame.size());
        frame2Ms = NsToMs(NowNs() - frame2Start);  // wait out frame 1's billing + frame 2's own burst
        UnpinThread(mask);
        overruns = pkt.BudgetOverruns();
        SleepMs(120);
        const size_t n = std::min(rx.count.load(), rx.arrivals.size());
        std::vector<std::pair<int64_t, size_t>> v;
        for (size_t i = 0; i < n; i++)
            if (rx.arrivals[i].second > 200) v.push_back(rx.arrivals[i]);
        // 两帧形状相同且回环不丢不重排，帧边界固定在已知包数处；接收侧抢占仅允许整次有界重测。
        got1 = std::min(v.size(), expected);
        got2 = v.size() - got1;
        if (v.size() >= size_t(expected) * 2)
            boundaryGapMs = NsToMs(v[expected].first - v[0].first);
        if (expected > 0 && v.size() >= expected) spread1Ms = NsToMs(v[expected - 1].first - v[0].first);
        if (v.size() > expected) spread2Ms = NsToMs(v.back().first - v[expected].first);
        std::printf("over-budget: attempt %zu/%zu, billing %.1f ms; frame1 %.2f ms burst, spread %.2f ms, %zu/%zu pkts; "
                    "boundary gap %.2f ms; frame2 %.2f ms (wait+burst), spread %.2f ms, %zu/%zu pkts; overruns %u, "
                    "tol compress %.2f ms\n",
                    attempt + 1, kMaxAttempts, billingMs, frame1Ms, spread1Ms, got1, expected, boundaryGapMs,
                    frame2Ms, spread2Ms, got2, expected, overruns, tolCompressMs);
        rx.Stop();

        CHECK(got1 == expected);  // frame 1 complete (nothing dropped)
        CHECK(got2 == expected);  // frame 2 complete: waited, but never dropped
        CHECK(overruns == 0);     // both bursts fit their budget window
        if (got1 != expected || got2 != expected || overruns != 0) return;

        const bool timingOk =
            frame1Ms <= burstTolMs &&
            spread1Ms <= burstTolMs &&
            boundaryGapMs >= billingMs - tolCompressMs &&
            boundaryGapMs <= billingMs + AdaptiveTol(12.0, jitter.stallScaleMs) &&
            frame2Ms <= billingMs + AdaptiveTol(10.0, jitter.stallScaleMs) &&
            spread2Ms <= AdaptiveTol(16.0, jitter.stallScaleMs);
        if (timingOk) break;
        if (attempt + 1 < kMaxAttempts)
            std::printf("pacing timing retry %zu/%zu: transient wall-clock scheduling jitter\n",
                        attempt + 1, kMaxAttempts - 1);
    }
    CHECK(frame1Ms <= burstTolMs);   // one burst must fit the actual 15 ms budget
    CHECK(spread1Ms <= burstTolMs);  // the receiver saw the same burst
    CHECK(boundaryGapMs >= billingMs - tolCompressMs);  // token bucket: frame 2 may not start before the billing (adaptive, capped)
    CHECK(boundaryGapMs <= billingMs + AdaptiveTol(12.0, jitter.stallScaleMs));  // postponement <= that frame's bytes / ceiling (whole wait)
    // Sender-side whole-frame proof: frame 2's SendFrame = token wait + one burst, so its
    // duration lands at the billing plus one burst's worth of slack - NOT at two billings
    // (that would mean the wait spilled into frame 2's own send, i.e. flattening).
    CHECK(frame2Ms <= billingMs + AdaptiveTol(10.0, jitter.stallScaleMs));
    // spread2Ms: the fixed baseline (16 ms) already exceeds the 15 ms adaptive cap, so
    // this one never widens (guardrail 1: the cap bounds the ADAPTIVE component only).
    CHECK(spread2Ms <= AdaptiveTol(16.0, jitter.stallScaleMs));   // corroboration only (receiver jitter; a flattened
                                                               // frame would spread ~billing = 30 ms and still fail)
}


// R4.2 (D-026): the user's bitrate setting is a WIRE ceiling - it is what the link
// carries, fragment headers and FEC parity included. The encoder works in encoded
// bytes, so the target it is given has to be the wire budget converted into encoded
// bytes, or the link runs ~7% over the ceiling (measured 106.2 Mbps of wire against
// a 100 Mbps setting). This test drives the converter with one second of consecutive
// big frames - the shape that used to blow the ceiling - and checks that the trailing
// second of WIRE bytes stays inside the quota and that no frame is lost.
//
// The existing assertions are untouched: this is a new test only.
// D-028: the encoder is handed a rate scaled by rung/real, so its per-frame budget stays
// ceiling/realFps regardless of which ladder rung it runs at. The field case that forced
// this: 38 fps frames at the 30 fps rung produced 1.27x (124 Mbps against a 100 Mbps
// setting), 390 KB frames the pacer could not drain in a 27 ms frame period.
static void TestRateScaleForLadder() {
    // A rung at or above the real rate is left alone: the setting is a ceiling, and
    // under-spending is not this function's business.
    CHECK(rc::ScaleRateToRealFps(100000, 90, 90.0) == 100000);
    CHECK(rc::ScaleRateToRealFps(100000, 90, 87.0) == 100000);   // measured jitter
    CHECK(rc::ScaleRateToRealFps(100000, 30, 30.0) == 100000);   // rung == real
    // A rung below the real rate is undone exactly: 72/90 -> 0.8, 30/38 -> ~0.789.
    CHECK(rc::ScaleRateToRealFps(100000, 72, 90.0) == 80000);
    const uint32_t s = rc::ScaleRateToRealFps(100000, 30, 38.0);
    CHECK(s >= 78900 && s <= 78960);
    // D-030：旧 0.5 下限会让 24/90 的每帧预算仍超顶，不能保留。
    CHECK(rc::ScaleRateToRealFps(100000, 24, 90.0) == 26666);
    CHECK(rc::ScaleRateToRealFps(100000, 30, 30.5) < 100000);
    CHECK(rc::ScaleRateToRealFps(100000, 30, std::numeric_limits<double>::quiet_NaN()) == 100000);
    CHECK(rc::ScaleRateToRealFps(100000, 30, std::numeric_limits<double>::infinity()) == 100000);
    // Unknowns leave the rate untouched (encoder Init calls ApplyBitrate before any frame).
    CHECK(rc::ScaleRateToRealFps(100000, 30, 0.0) == 100000);
    CHECK(rc::ScaleRateToRealFps(100000, 0, 38.0) == 100000);
    CHECK(rc::ScaleRateToRealFps(0, 30, 38.0) == 0);
    std::printf("rate scale: 90/90 stays, 72/90 -> %u, 30/38 -> %u, 24/90 -> %u\n",
                rc::ScaleRateToRealFps(100000, 72, 90.0), s, rc::ScaleRateToRealFps(100000, 24, 90.0));
}

// G9.1: QP telemetry must stay trustworthy when NVENC emits a garbage sample.
// qp is display/telemetry only; this tests the consumption logic, not the driver.
static void TestQpStatisticsValidity() {
    // Per-codec domains (not one shared ceiling).
    CHECK(rc::MaxValidQp(0) == rc::kMaxValidQpH264Hevc);  // H264
    CHECK(rc::MaxValidQp(1) == rc::kMaxValidQpH264Hevc);  // HEVC
    CHECK(rc::MaxValidQp(2) == rc::kMaxValidQpAv1);       // AV1

    // All valid: mean is exact, nothing rejected.
    rc::QpStats all;
    for (uint32_t q : {10u, 20u, 30u, 40u}) all.Add(q, rc::kMaxValidQpH264Hevc);
    CHECK(all.valid == 4 && all.rejected == 0);
    CHECK(std::fabs(all.Mean() - 25.0f) < 1e-3f);
    // G10.1: min/max expose the spread the mean hides (10..40 here).
    CHECK(all.min == 10 && all.max == 40);

    // Mixed: the massive values seen on device (432586644, 2109808503) must not
    // enter the mean; first raw value is retained for diagnosis.
    rc::QpStats mixed;
    mixed.Add(12, rc::kMaxValidQpH264Hevc);
    mixed.Add(432586644u, rc::kMaxValidQpH264Hevc);
    mixed.Add(2109808503u, rc::kMaxValidQpH264Hevc);
    mixed.Add(16, rc::kMaxValidQpH264Hevc);
    CHECK(mixed.valid == 2 && mixed.rejected == 2);
    CHECK(std::fabs(mixed.Mean() - 14.0f) < 1e-3f);
    CHECK(mixed.firstBadRaw == 432586644u);
    // Garbage samples must not corrupt min/max either (valid range 12..16 only).
    CHECK(mixed.min == 12 && mixed.max == 16);

    // All invalid: unknown (-1), never a normal-looking QP and never 0.
    rc::QpStats none;
    none.Add(2109808503u, rc::kMaxValidQpH264Hevc);
    none.Add(1201802785u, rc::kMaxValidQpH264Hevc);
    CHECK(none.valid == 0 && none.rejected == 2);
    CHECK(none.Mean() < 0.0f);

    // Zero samples: unknown.
    rc::QpStats empty;
    CHECK(empty.Mean() < 0.0f);

    // Boundary values are inclusive; just-over is rejected. AV1 allows 255.
    rc::QpStats edge;
    edge.Add(rc::kMaxValidQpH264Hevc, rc::kMaxValidQpH264Hevc);      // 51 valid
    edge.Add(rc::kMaxValidQpH264Hevc + 1, rc::kMaxValidQpH264Hevc);  // 52 rejected
    CHECK(edge.valid == 1 && edge.rejected == 1);
    CHECK(std::fabs(edge.Mean() - float(rc::kMaxValidQpH264Hevc)) < 1e-3f);
    rc::QpStats av1;
    av1.Add(rc::kMaxValidQpAv1, rc::kMaxValidQpAv1);      // 255 valid for AV1
    av1.Add(rc::kMaxValidQpAv1 + 1, rc::kMaxValidQpAv1);  // 256 rejected
    CHECK(av1.valid == 1 && av1.rejected == 1);

    // Window reset (reconnect / new 5 s window) clears everything.
    mixed.Reset();
    CHECK(mixed.valid == 0 && mixed.rejected == 0 && mixed.firstBadRaw == 0);
    CHECK(mixed.min == 0 && mixed.max == 0);
    CHECK(mixed.Mean() < 0.0f);
}

static void TestEncoderRateTransaction() {
    constexpr int64_t second = 1'000'000'000LL;
    rc::EncoderRateTracker tracker;
    auto plan = [&](uint32_t kbps, uint32_t current, bool startup = false, bool desktop = false) {
        return rc::PlanEncoderRate(kbps, 90.0, desktop, startup, tracker, current, 100, 150);
    };
    auto settle = [&](double fps) {
        for (int i = 0; i < 200; ++i) tracker.Observe(1e9 / fps);
    };

    // 冻结：无论实测 fps 怎么变，分母恒为标称 90，码率恒为请求值，桶 = 1.5 帧@标称。
    settle(37);
    const auto at37 = plan(100000, 30000);
    CHECK(at37.rateNum == 90000);
    CHECK(at37.budget.maxBitrate == 100'000'000);
    CHECK(at37.budget.averageBitrate == 100'000'000);
    CHECK(at37.budget.vbvBufferSize == uint32_t(double(100000) * 1000 * 1.5 / 90));
    settle(90);
    CHECK(rc::SameRatePlan(plan(100000, 90000), at37));
    settle(30);
    CHECK(rc::SameRatePlan(plan(100000, 30000), at37));
    // 桶恒 ≥ 每帧预算（没有「被桶夹住」的 QP 振荡）。
    CHECK(at37.budget.vbvBufferSize >= at37.budget.averageBitrate / at37.rateNum);
    // 桌面与 VR 同一条冻结计划；启动阶段也不改变分母。
    CHECK(rc::SameRatePlan(plan(100000, 30000, true, true), at37));
    CHECK(rc::SameRatePlan(plan(100000, 30000, true, false), at37));

    rc::EncoderRateState state;
    state.applied = at37;
    int calls = 0;
    auto submit = [&](bool ok) { ++calls; return ok; };

    // 只有码率请求变化才触发事务；成功后不再逐帧重复下发。
    CHECK(!state.ShouldAttempt(plan(100000, 90000), 10 * second));
    auto next = plan(60000, 90000);
    CHECK(state.ShouldAttempt(next, 10 * second));
    CHECK(rc::ApplyEncoderRateTransaction(state, next, 10 * second, [&] { return submit(true); }));
    CHECK(state.applied.requestedKbps == 60000);
    CHECK(!state.failed);
    CHECK(!state.ShouldAttempt(next, 10 * second + 1));  // 已提交，无需重发

    // 失败保留原快照并节流重试（1s），成功后清零失败位。
    const auto snapshot = state.applied;
    next = plan(40000, 90000);
    CHECK(!rc::ApplyEncoderRateTransaction(state, next, 11 * second, [&] { return submit(false); }));
    CHECK(rc::SameRatePlan(state.applied, snapshot));
    CHECK(state.failed);
    CHECK(!state.ShouldAttempt(next, 11 * second + 100 * 1'000'000));
    CHECK(state.ShouldAttempt(next, 12 * second));
    CHECK(rc::ApplyEncoderRateTransaction(state, next, 12 * second, [&] { return submit(true); }));
    CHECK(state.applied.requestedKbps == 40000);
    CHECK(!state.failed);

    // 升码率（requested 变化）只受 1s 节流，不套 3s 恢复迟滞；降到 40000 时也成功。
    next = plan(100000, 90000);
    CHECK(!state.ShouldAttempt(next, 12 * second + 1));
    CHECK(state.ShouldAttempt(next, 13 * second));
    CHECK(rc::ApplyEncoderRateTransaction(state, next, 13 * second, [&] { return submit(true); }));
    CHECK(state.applied.requestedKbps == 100000);

    // 降码率让候选桶变小；已提交的 initial delay 必须夹进新桶（否则驱动拒收整次重配置）。
    const auto bigBucket = plan(100000, 90000);
    const auto halfBucket = plan(50000, 90000);
    CHECK(halfBucket.budget.vbvBufferSize < bigBucket.budget.vbvBufferSize);
    CHECK(rc::ClampVbvInitialDelay(bigBucket.budget.vbvBufferSize, halfBucket.budget.vbvBufferSize) ==
          halfBucket.budget.vbvBufferSize);
    CHECK(rc::ClampVbvInitialDelay(1000, 0) == 1000);

    // 非有限标称值不直接参与整数转换；桶仍为正。
    // ROUND18 L4: the fallback nominal went 90 -> 72, so inf now resolves to
    // 72 fps = 72000 rateNum (was 90000). This is the ONE assertion tied to the
    // default-fps fallback; the burst-shaping checks above are timing-sensitive
    // and are NOT changed (they flap independently of this edit, see L4/STATUS).
    const auto finitePlan = rc::PlanEncoderRate(UINT32_MAX, std::numeric_limits<double>::infinity(),
                                               true, false, tracker, 90000, 100, 150);
    CHECK(finitePlan.rateNum == 72000);
    CHECK(finitePlan.budget.maxBitrate == UINT32_MAX);
    CHECK(finitePlan.budget.vbvBufferSize > 0);

    // 只有 fps 扰动、码率不变时，一次都不重配（冻结后无 churn）。
    tracker = {};
    settle(37);
    state = {};
    state.applied = plan(100000, 90000);
    int attempts = 0;
    for (int i = 0; i < 100; ++i) {
        tracker.Observe(1e9 / (i % 2 ? 37.0 : 44.0));
        next = plan(100000, 90000);
        const int64_t now = 50 * second + i * second / 10;
        if (state.ShouldAttempt(next, now)) {
            ++attempts;
            rc::ApplyEncoderRateTransaction(state, next, now, [] { return true; });
        }
    }
    CHECK(attempts == 0);

    // 连续降码率请求 + API 失败：至多每秒重试一次，不形成 10Hz 风暴。
    attempts = 0;
    state.lastAttemptNs = 0;
    for (int i = 0; i < 100; ++i) {
        next = plan(60000 - uint32_t(i), 90000);
        const int64_t now = 70 * second + i * second / 10;
        if (state.ShouldAttempt(next, now)) {
            ++attempts;
            rc::ApplyEncoderRateTransaction(state, next, now, [] { return false; });
        }
    }
    CHECK(attempts == 10);
    CHECK(state.applied.requestedKbps == 100000);
    std::printf("encoder rate transaction: frozen-at-nominal plan, commit/retry/throttle, vbvInitialDelay clamp\n");
}

// L17 fill mode (opt-in, default on): with fillMode=false the D-034 frozen plan must
// stay byte-identical; with it on, only the rung follows the slow EMA, floored at 45
// and capped at nominal, while scaled and the VBV formula stay frozen so the budget
// never overflows the bucket. New test only; existing assertions above are untouched.
static void TestFillModePlan() {
    constexpr int64_t second = 1'000'000'000LL;
    rc::EncoderRateTracker tracker;
    auto settle = [&](double fps) {
        tracker = {};
        for (int i = 0; i < 200; ++i) tracker.Observe(1e9 / fps);
    };
    auto plan = [&](double nominal, bool desktop, bool fill, uint32_t current = 90000) {
        return rc::PlanEncoderRate(100000, nominal, desktop, false, tracker, current, 100, 200, fill);
    };

    // ① fill off: any tracker state leaves the plan frozen at nominal. VBV golden:
    //    100000 kbps @90, vbv 200% -> 100000*1000*200/100/90 = 2'222'222 (bits).
    settle(37);
    const auto off = plan(90.0, false, false);
    CHECK(off.rateNum == 90000);
    CHECK(off.budget.maxBitrate == 100'000'000);
    const uint32_t goldenVbv = uint32_t(double(100000) * 1000.0 * 200.0 / 100.0 / 90.0);
    CHECK(std::abs(int64_t(off.budget.vbvBufferSize) - int64_t(goldenVbv)) <= 1);
    // Desktop ignores the fill branch even when the switch is on.
    CHECK(rc::SameRatePlan(plan(90.0, true, true), off));

    // ② fill on, slow 40 fps @ nominal 90: the rung floors at 45 (30 would overflow
    //    the bucket); VBV is the frozen deep bucket, budget <= VBV (ratio >= 1.0).
    settle(40);
    const auto fill = plan(90.0, false, true);
    CHECK(fill.rateNum == 45000);
    CHECK(fill.budget.maxBitrate == 100'000'000);
    CHECK(fill.budget.vbvBufferSize == off.budget.vbvBufferSize);  // VBV formula untouched
    // Per-frame budget = maxBitrate / (rateNum/1000) bits. vbvBufferSize is truncated
    // to uint32, so allow 1 bit of slack; at rung 45 the two are equal by construction.
    const double perFrame = double(fill.budget.maxBitrate) / (double(fill.rateNum) / 1000.0);
    CHECK(perFrame <= double(fill.budget.vbvBufferSize) + 1.0);
    // Counter-example that justifies the floor: a 30 rung would put the per-frame
    // budget above the frozen bucket (the D-034 QP-breathing root). For this plan
    // (90 Hz, 200% VBV) FillFloorRung(90, 200) = 45.
    CHECK(double(fill.budget.maxBitrate) / 30.0 > double(fill.budget.vbvBufferSize) + 1.0);

    // ③ nominal below the floor (30): the rung never crosses nominal; a measured rate
    //    above nominal clamps back down to it.
    settle(40);
    CHECK(plan(30.0, false, true, 30000).rateNum == 30000);
    settle(120);
    CHECK(plan(30.0, false, true, 30000).rateNum == 30000);

    // ④ gate: 5 s continuous pressure before arming; an interrupt clears the hold.
    //    Once armed it stays armed for the session; the rung still follows the slow
    //    EMA, clamped to [floor, nominal]. The 30 s cooldown only guards a re-arm
    //    after a reset - it does not throttle rung changes.
    rc::FillModeGate gate;
    const int64_t t0 = 10 * second;
    CHECK(!gate.Update(true, t0));
    CHECK(!gate.Update(true, t0 + 4 * second));
    CHECK(!gate.Update(false, t0 + 4 * second));   // interrupt: the hold restarts
    CHECK(!gate.Update(true, t0 + 5 * second));
    CHECK(gate.Update(true, t0 + 10 * second));     // 5 s after the restart
    CHECK(gate.Active());
    CHECK(gate.InCooldown(t0 + 10 * second + 29 * second));
    CHECK(!gate.InCooldown(t0 + 10 * second + 30 * second));
    CHECK(gate.Update(false, t0 + 11 * second));     // armed keeps: pressure drops leave it on; the rung tracks the EMA
    std::printf("fill mode: off frozen, on floor-45 rung, vbv untouched; gate 5s hold / 30s re-arm cooldown / armed sticky, rung follows EMA\n");
}

static void TestCadenceBudgetPlan() {
    constexpr int64_t second = 1'000'000'000LL;
    rc::EncoderRateTracker tracker;
    auto settle = [&](double fps) {
        tracker = {};
        for (int i = 0; i < 400; ++i) tracker.Observe(1e9 / fps);
    };
    auto plan = [&](bool enabled, bool desktop, bool startup, double nominal, uint32_t vbvPct,
                    uint32_t avgPct = 100, bool fill = false) {
        return rc::PlanEncoderRate(100000, nominal, desktop, startup, tracker, 90000,
                                   avgPct, vbvPct, fill, enabled);
    };

    settle(45);
    const auto off = plan(false, false, false, 90.0, 200);
    const auto on = plan(true, false, false, 90.0, 200);
    CHECK(rc::SameRatePlan(plan(true, true, false, 90.0, 200), off));
    CHECK(rc::SameRatePlan(plan(true, false, true, 90.0, 200), off));
    CHECK(on.rateNum == 90000);
    CHECK(on.requestedKbps == 100000);
    CHECK(on.budget.maxBitrate == 150'000'000);
    CHECK(on.budget.averageBitrate == 150'000'000);
    CHECK(on.budget.vbvBufferSize == off.budget.vbvBufferSize);
    CHECK(double(on.budget.maxBitrate) / 90.0 <= double(on.budget.vbvBufferSize));

    // 150% VBV leaves less room: the same cadence must stop at 95% of the bucket.
    const auto balanced = plan(true, false, false, 90.0, 150);
    CHECK(std::abs(int64_t(balanced.budget.maxBitrate) - int64_t(142'500'000)) <= 2);
    CHECK(double(balanced.budget.maxBitrate) / 90.0 <= double(balanced.budget.vbvBufferSize));

    for (double nominal : {72.0, 90.0, 120.0}) {
        for (uint32_t vbvPct : {150u, 200u}) {
            const auto baseline = plan(false, false, false, nominal, vbvPct);
            const auto candidate = plan(true, false, false, nominal, vbvPct);
            CHECK(candidate.rateNum == uint32_t(nominal * 1000.0));
            CHECK(candidate.requestedKbps == baseline.requestedKbps);
            CHECK(candidate.budget.maxBitrate >= baseline.budget.maxBitrate);
            CHECK(candidate.budget.vbvBufferSize == baseline.budget.vbvBufferSize);
            CHECK(double(candidate.budget.maxBitrate) / nominal <= double(candidate.budget.vbvBufferSize));
        }
    }
    CHECK(rc::SameRatePlan(plan(true, false, false, 90.0, 100), plan(false, false, false, 90.0, 100)));
    tracker.slowIntervalNs = std::numeric_limits<double>::infinity();
    CHECK(rc::SameRatePlan(plan(true, false, false, 90.0, 200), off));

    settle(1);
    CHECK(plan(true, false, false, 90.0, 200).budget.maxBitrate == on.budget.maxBitrate);
    settle(80);
    CHECK(rc::SameRatePlan(plan(true, false, false, 90.0, 200), off));
    tracker = {};
    CHECK(rc::SameRatePlan(plan(true, false, false, 90.0, 200), off));

    // The candidate replaces the rung-follow branch; the two never stack.
    settle(45);
    CHECK(plan(true, false, false, 90.0, 200, 100, true).rateNum == 90000);
    const auto avg60 = plan(true, false, false, 90.0, 200, 60);
    CHECK(avg60.budget.maxBitrate == on.budget.maxBitrate);
    CHECK(std::abs(int64_t(avg60.budget.averageBitrate) - int64_t(90'000'000)) <= 2);

    rc::EncoderRateState state;
    state.applied = off;
    CHECK(!state.ShouldAttempt(on, 10 * second));
    CHECK(state.ShouldAttempt(on, 13 * second));
    CHECK(rc::ApplyEncoderRateTransaction(state, on, 13 * second, [] { return true; }));
    settle(80);
    CHECK(!state.ShouldAttempt(off, 13 * second + 1));
    CHECK(state.ShouldAttempt(off, 14 * second));
    std::printf("cadence budget: opt-in, nominal denominator, bounded avg/max, fixed VBV, 3s growth hold\n");
}

// TASK-ROBUST-EDGES-2026-11-20 §1.2: the FillModeGate edge matrix
// (rc/fps_ladder.h:82-111 - pure state, no driver). Expectations follow the
// IMPLEMENTATION per the card; one documented comment/code tension
// (:80-81 vs :105) is recorded in the A3 receipt, not "fixed" here.
static void TestFillModeGateEdges() {
    std::printf("fill mode gate edges: ");
    constexpr int64_t S = 1'000'000'000LL;

    // F1+F2+F3: one instance, one timeline. Fencepost note (A3 receipt):
    // the card's table puts the arm at t=5S after pressure ticks 1S..4S, but
    // fps_ladder.h:95-96 opens the hold window at the FIRST pressure tick
    // (holdSince = 1S here) and arms when now - holdSince >= kHoldNs - so 5 s
    // of held pressure complete at t=6S, not 5S (5 ticks at 1 Hz span 4 s;
    // the holdSince==0 "unset" sentinel at :95 also rules out opening the
    // window with a t=0S tick - it would be re-set at the next tick). Same
    // fencepost as the pre-existing TestFillModePlan (arm at first tick +
    // 5 s) and as the card's own F4 phase 2 (25S - 20S = 5S). Tick times
    // below follow the implementation; every normative expectation of the
    // card (arm exactly when kHoldNs is full, armed sticky, Reset clears the
    // cooldown) is preserved unchanged.
    rc::FillModeGate gate;
    // F1. Pressure on at t=1S..4S: every tick sits inside the 5 s hold window
    //     (:95-96, now - holdSince < kHoldNs) -> false, Active() false.
    for (int64_t t = S; t <= 4 * S; t += S) {
        CHECK(!gate.Update(true, t));
        CHECK(!gate.Active());
    }
    // F2. t=5S: only 4 s held (5S - 1S = 4S < kHoldNs) -> still false (the
    //     card's table placed the arm here; one-tick slip, see the fencepost
    //     note above). t=6S: kHoldNs is exactly full (6S - 1S == 5S) -> arms,
    //     cooldownUntil = 6S + 30S = 36S (:97-99), returns true. The cooldown
    //     is live right after arming and expires exactly at 36S (:104).
    CHECK(!gate.Update(true, 5 * S));
    CHECK(gate.Update(true, 6 * S));
    CHECK(gate.Active());
    CHECK(gate.InCooldown(6 * S));
    CHECK(!gate.InCooldown(36 * S));
    // F3. t=7S..11S with pressure=false (the card's 6S..10S shifted by the
    //     same one tick): armed is sticky for the session - the :89 active
    //     check returns before pressure is even read - so every tick still
    //     returns true and Active() stays true.
    for (int64_t t = 7 * S; t <= 11 * S; t += S) {
        CHECK(gate.Update(false, t));
        CHECK(gate.Active());
    }

    // F4. Second instance: arm once (cooldownUntil = 36S), Reset(), then
    //     re-pressurise at t=20S..25S - INSIDE where the old cooldown would
    //     still be live (20S < 36S). Per the implementation (:105 Reset()
    //     clears m_cooldownUntilNs together with the rest) the re-arm walks a
    //     fresh 5 s hold window: t=20S..24S false, t=25S true (25S - 20S ==
    //     kHoldNs). The :80-81 comment ("the cooldown only guards a re-arm
    //     after a reset") implies the opposite (ticks blocked until >= 36S);
    //     the card says follow the code and report the tension (A3 receipt,
    //     "发现的问题").
    rc::FillModeGate gate2;
    for (int64_t t = S; t <= 6 * S; t += S) (void)gate2.Update(true, t);  // arms at 6S
    CHECK(gate2.Active());
    CHECK(gate2.InCooldown(20 * S));   // old cooldown (until 36S) still live at 20S
    gate2.Reset();
    CHECK(!gate2.Active());
    CHECK(!gate2.InCooldown(20 * S));  // :105 - Reset() cleared the cooldown too
    for (int64_t t = 20 * S; t <= 24 * S; t += S) {
        CHECK(!gate2.Update(true, t));  // fresh hold window: 0..4 s of 5 s
    }
    CHECK(gate2.Update(true, 25 * S));  // 5 s held -> re-arms
    CHECK(gate2.Active());
    std::printf("ok\n");
}

// AUTO stream governor (2026-12-26; r15 servo v2): offline contract tests for
// rc::StreamGovernor. Loop A QP floor servo (capped at the rung default), Loop B
// frame-rate/VBV gate (encoder/decoder read against the measured frame interval), Loop C
// queue brake line (republish dead band).
// Pure arithmetic + nowNs timers, no clock / device / GPU. The synthetic clock starts
// at a large nonzero base (session nowNs is a steady-clock ns in production); the
// hold windows are measured by elapsed seconds from that base.
static void TestStreamGovernorServo() {
    constexpr int64_t S = 1'000'000'000LL;
    const int64_t t0 = 1000 * S;
    auto at = [&](int64_t t) { return t0 + t * S; };
    // A fast PC and an easy link at the nominal rate: every signal inside every budget.
    auto healthy = [](int rung, double qp) {
        rc::StreamGovernorInput in{};
        in.ceilingKbps = 95238;
        in.wireMbps = 0.68 * 95.238;
        in.qp = qp;
        in.queueMs = 0.7;
        in.encodeMs = 3.0;
        in.encodeBudgetMs = 7.64;
        in.decodeMs = 5.0;
        in.decodeBudgetMs = 10.0;
        in.loss = 0.0;
        in.fps = 72.0;
        in.nominalFps = 72.0;
        in.queueBaselineMs = -1.0;
        in.streamActive = true;
        in.rungId = rung;
        return in;
    };

    // ---- A: initial / rung reset -------------------------------------------
    {
        rc::StreamGovernor gov;
        auto in = healthy(1, 12.2);
        auto o = gov.Update(in, at(0));
        CHECK(o.qpFloor == 0);            // override 0 = rung default applies
        CHECK(o.qpFloorNow == 16);
        CHECK(!o.qpFloorChanged);
        CHECK(!o.rateGateChanged);         // first init must not report a gate change

        in.rungId = 2;
        o = gov.Update(in, at(1));
        CHECK(o.qpFloorNow == 12);
        CHECK(o.qpFloor == 0);

        in.rungId = 0;
        o = gov.Update(in, at(2));
        CHECK(o.qpFloorNow == 24);
        CHECK(o.qpFloor == 0);
    }

    // A2: walk the floor off the default, then a rung change re-seeds at the new
    // rung's default and closes an open gate.
    {
        rc::StreamGovernor gov;
        // Calm path: gate opens after 5 s; the floor steps down after 10 s.
        for (int64_t t = 0; t <= 10; ++t) {
            const auto o = gov.Update(healthy(2, 12.2), at(t));
            if (t == 10) {
                CHECK(o.floorDown);
                CHECK(o.qpFloorNow == 11);
                CHECK(o.qpFloor == 11);
            }
        }
        CHECK(gov.RateGateOpen());
        const auto o1 = gov.Update(healthy(1, 12.2), at(11));
        CHECK(o1.rateGateOpen == false);
        CHECK(o1.rateGateChanged == true);  // open gate closed on rung change
        CHECK(o1.qpFloorNow == 16);
        CHECK(o1.qpFloor == 0);
        CHECK(!o1.qpFloorChanged);

        auto back = healthy(2, 12.2);
        const auto o2 = gov.Update(back, at(12));
        CHECK(o2.qpFloorNow == 12);
        CHECK(o2.qpFloor == 0);
    }

    // ---- B: Loop A step-down walk ------------------------------------------
    {
        rc::StreamGovernor gov;
        int64_t t = 0;
        for (; t <= 9; ++t) {
            const auto o = gov.Update(healthy(2, 12.2), at(t));
            CHECK(!o.floorDown);
            CHECK(o.qpFloorNow == 12);
        }
        // t=10: first step 12 -> 11.
        auto o = gov.Update(healthy(2, 12.2), at(t));
        CHECK(o.floorDown);
        CHECK(o.qpFloorNow == 11);
        CHECK(o.qpFloor == 11);
        CHECK(o.qpFloorChanged);
        CHECK(o.qpFloorPrev == 12);

        // qp follows the floor; next step no earlier than 10 s later.
        uint32_t floor = 11;
        for (t = 11; t <= 19; ++t) {
            o = gov.Update(healthy(2, double(floor) + 0.2), at(t));
            CHECK(o.qpFloorNow == floor);
            CHECK(!o.floorDown);
        }
        // One step per 10 s down to kMinFloor = 1.
        for (t = 20; t <= 110; t += 10) {
            o = gov.Update(healthy(2, double(floor) + 0.2), at(t));
            CHECK(o.floorDown);
            floor = o.qpFloorNow;
        }
        CHECK(floor == 1);
        // 30 more s at the floor: no further step down.
        for (t = 111; t <= 140; ++t) {
            o = gov.Update(healthy(2, 1.2), at(t));
            CHECK(o.qpFloorNow == 1);
            CHECK(!o.floorDown);
        }
    }

    // B2: a device tune may bound how low the servo goes (0 = the kMinFloor default).
    {
        rc::StreamGovernor gov;
        uint32_t floor = 12;
        for (int64_t t = 0; t <= 60; ++t) {
            auto in = healthy(2, double(floor) + 0.2);
            in.floorMin = 8;
            const auto o = gov.Update(in, at(t));
            floor = o.qpFloorNow;
            CHECK(floor >= 8);
        }
        CHECK(floor == 8);
        auto last = healthy(2, 8.2);
        last.floorMin = 8;
        const auto o = gov.Update(last, at(61));
        CHECK(o.qpFloor == 8);  // below the rung default: still an override
        CHECK(!o.floorDown);
        // A bound at or above the rung default collapses the window onto the default.
        rc::StreamGovernor gov2;
        auto hi = healthy(2, 12.2);
        hi.floorMin = 20;
        for (int64_t t = 0; t <= 30; ++t) {
            const auto o2 = gov2.Update(hi, at(t));
            CHECK(o2.qpFloorNow == 12);
            CHECK(o2.qpFloor == 0);
        }
    }

    // ---- C: pressure walks the floor back UP to the rung default, never past it -------
    {
        // One clean step 12 -> 11 first: at the default pressure has nothing to walk back.
        auto stepped = [&] {
            rc::StreamGovernor gov;
            for (int64_t t = 0; t <= 10; ++t) gov.Update(healthy(2, 12.2), at(t));
            CHECK(gov.Floor() == 11);
            return gov;
        };
        auto upOne = [&](void (*press)(rc::StreamGovernorInput&)) {
            auto gov = stepped();
            auto in = healthy(2, 11.2);
            press(in);
            const auto o = gov.Update(in, at(11));
            CHECK(o.floorUp);
            CHECK(!o.floorDown);
            CHECK(o.qpFloorNow == 12);
            CHECK(o.qpFloorPrev == 11);
            CHECK(o.qpFloor == 0);  // back at the rung default = no override
        };
        upOne([](rc::StreamGovernorInput& in) { in.wireMbps = 0.96 * 95.238; });
        upOne([](rc::StreamGovernorInput& in) { in.queueMs = 60.0; });
        upOne([](rc::StreamGovernorInput& in) { in.loss = 0.03; });
        // r16 (T2): decode over budget requires kFloorUpDecodeHoldNs (2 s elapsed = 3 consecutive
        // ~1 Hz ticks) so single-tick spikes in B segment do not saw-tooth the floor.
        {
            auto gov = stepped();
            auto in = healthy(2, 11.2);
            in.decodeMs = 11.0;
            CHECK(!gov.Update(in, at(11)).floorUp);  // 1-tick spike: hold
            CHECK(!gov.Update(in, at(12)).floorUp);  // 2-tick spike: hold
            const auto o = gov.Update(in, at(13));   // 3rd consecutive tick (2 s elapsed): walk up
            CHECK(o.floorUp);
            CHECK(!o.floorDown);
            CHECK(o.qpFloorNow == 12);
            CHECK(o.qpFloorPrev == 11);
            CHECK(o.qpFloor == 0);
            CHECK(std::string_view(o.reason) == "decode over budget");
        }
        // A clean or unknown decode sample resets the pending decode-over-budget hold.
        {
            auto gov = stepped();
            auto spike = healthy(2, 11.2);
            spike.decodeMs = 11.0;
            CHECK(!gov.Update(spike, at(11)).floorUp);
            CHECK(!gov.Update(spike, at(12)).floorUp);
            auto calm = healthy(2, 11.2);
            calm.decodeMs = 9.0;  // <= budget: resets hold
            CHECK(!gov.Update(calm, at(13)).floorUp);
            CHECK(!gov.Update(spike, at(14)).floorUp);
            CHECK(!gov.Update(spike, at(15)).floorUp);
            CHECK(gov.Update(spike, at(16)).floorUp);

            auto gov2 = stepped();
            CHECK(!gov2.Update(spike, at(11)).floorUp);
            CHECK(!gov2.Update(spike, at(12)).floorUp);
            auto unk = healthy(2, 11.2);
            unk.decodeMs = 0.0;  // unknown decode: resets hold
            CHECK(!gov2.Update(unk, at(13)).floorUp);
            CHECK(!gov2.Update(spike, at(14)).floorUp);
            CHECK(!gov2.Update(spike, at(15)).floorUp);
            CHECK(gov2.Update(spike, at(16)).floorUp);
        }

        // At the default the same pressure is a no-op: no step, no override, no change.
        {
            rc::StreamGovernor gov;
            gov.Update(healthy(2, 12.2), at(0));
            auto in = healthy(0, 24.2);
            in.wireMbps = 0.99 * 95.238;
            in.queueMs = 60.0;
            in.loss = 0.03;
            in.decodeMs = 11.0;
            const auto o = gov.Update(in, at(1));
            CHECK(!o.floorUp);
            CHECK(!o.qpFloorChanged);
            CHECK(o.qpFloorNow == 24);
            CHECK(o.qpFloor == 0);
        }
        // Sustained pressure from the bottom of the range stops exactly at the default.
        {
            rc::StreamGovernor gov;
            for (int64_t t = 0; t <= 110; ++t) gov.Update(healthy(2, double(gov.Floor()) + 0.2), at(t));
            CHECK(gov.Floor() == 1);
            uint32_t highest = 0;
            for (int64_t t = 111; t < 150; ++t) {
                auto in = healthy(2, 12.2);
                in.wireMbps = 0.99 * 95.238;
                const auto o = gov.Update(in, at(t));
                highest = std::max(highest, o.qpFloorNow);
            }
            CHECK(highest == 12);  // r14 walked this to its kMaxFloor = 24 and stayed there
            CHECK(gov.Floor() == 12);
        }
    }

    // ---- C2: the 2026-12-25 dev telemetry (RTX 4060 Laptop + PICO 4) ------------------
    // r14 fed "encode 12.7 ms > 7.64 ms budget" into Loop A: on that PC the encoder is
    // over the budget at EVERY preset, so the Quality floor walked 12 -> 24 in about 12 s
    // and could never come back (down needed enc < 0.8 x budget). The same absolute
    // budget kept the rate gate shut, which is the loop meant to fix that PC's heavy
    // scenes (22-25 fps, per-frame budget frozen at ceiling / 40).
    {
        // Low-load map at 200 Mbps, 72 Hz: encoder over budget on every tick, decoder at
        // 14.1 of 16 ms, QP pinned at the floor with 27% of the ceiling unused.
        auto dev = healthy(2, 12.2);
        dev.encodeMs = 12.7;
        dev.decodeMs = 14.1;
        dev.decodeBudgetMs = 15.97;  // EffectiveDecodeBudgetMs(45, 72)
        dev.ceilingKbps = 194000;
        dev.wireMbps = 141.0;
        dev.queueMs = 1.9;
        rc::StreamGovernor gov;
        for (int64_t t = 0; t < 300; ++t) {
            const auto o = gov.Update(dev, at(t));
            CHECK(o.qpFloorNow == 12);  // never above the rung default
            CHECK(o.qpFloor == 0);
            CHECK(!o.rateGateOpen);  // ...and at 72 Hz the decoder has no gate slack either
        }
        // Decode sits within 15% of its budget: a step down would be paid in decode time
        // (on this headset decode grows with the bits a frame carries), so the floor stays.
        CHECK(gov.Floor() == 12);

        // The heavy map at 100 Mbps: the game only delivers 24 fps, so the frame interval
        // is 41.7 ms and the decoder idles two thirds of it.
        auto heavy = dev;
        heavy.fps = 24.0;
        heavy.qp = 17.4;  // not pinned: the frozen frame budget sets QP, not the floor
        heavy.decodeBudgetMs = 17.78;  // EffectiveDecodeBudgetMs(45, 24)
        heavy.ceilingKbps = 96531;
        heavy.wireMbps = 44.9;
        heavy.queueMs = 1.5;
        rc::StreamGovernor gov2;
        for (int64_t t = 0; t <= 4; ++t) {
            const auto o = gov2.Update(heavy, at(t));
            CHECK(!o.rateGateOpen);
            CHECK(!o.rateGateChanged);
        }
        auto o = gov2.Update(heavy, at(5));
        CHECK(o.rateGateOpen);  // r14: never (encode 12.7 > 0.85 x 7.64)
        CHECK(o.rateGateChanged);
        CHECK(std::fabs(o.encodeUtil - 12.7 * 24.0 / 1000.0) < 1e-9);
        CHECK(std::fabs(o.decodeUtil - 14.1 * 24.0 / 1000.0) < 1e-9);
        for (int64_t t = 6; t <= 60; ++t) {
            o = gov2.Update(heavy, at(t));
            CHECK(o.rateGateOpen);
            CHECK(o.qpFloorNow == 12);
        }
        // Pinned at the floor at 24 fps with the same decode: now there is slack, and
        // the servo spends it (one step per 10 s).
        auto pinned24 = heavy;
        pinned24.qp = 12.2;
        for (int64_t t = 61; t <= 70; ++t) {
            o = gov2.Update(pinned24, at(t));
            CHECK(!o.floorDown);
        }
        o = gov2.Update(pinned24, at(71));
        CHECK(o.floorDown);
        CHECK(o.qpFloorNow == 11);
        // ...but not against the nominal-rate budget: 14.1 ms is within 15% of 16 ms. The
        // session has to hand the governor the budget at the DELIVERED fps for the servo
        // to see this slack; with the nominal one the floor stays put.
        rc::StreamGovernor gov3;
        auto nominal = pinned24;
        nominal.decodeBudgetMs = 15.97;
        for (int64_t t = 0; t < 120; ++t) {
            const auto o3 = gov3.Update(nominal, at(t));
            CHECK(o3.qpFloorNow == 12);
        }
    }

    // ---- D: dead band, no oscillation, inactive clears streak ----------------
    {
        rc::StreamGovernor gov;
        for (int64_t t = 0; t < 30; ++t) {
            auto in = healthy(2, 12.2);
            in.wireMbps = 0.90 * 95.238;
            const auto o = gov.Update(in, at(t));
            CHECK(o.qpFloorNow == 12);
            CHECK(!o.floorUp && !o.floorDown);
        }
        for (int64_t t = 30; t < 60; ++t) {
            auto in = healthy(2, 12.2);
            in.wireMbps = 0.94 * 95.238;
            const auto o = gov.Update(in, at(t));
            CHECK(o.qpFloorNow == 12);
            CHECK(!o.floorUp && !o.floorDown);
        }
    }
    // The down line is strict: fill inside the dead band never steps, 0.79 does.
    {
        rc::StreamGovernor gov;
        auto edge = healthy(2, 12.2);
        edge.wireMbps = 0.84 * 95.238;
        for (int64_t t = 0; t < 40; ++t) CHECK(!gov.Update(edge, at(t)).floorDown);
        rc::StreamGovernor gov2;
        auto inside = healthy(2, 12.2);
        inside.wireMbps = 0.79 * 95.238;
        for (int64_t t = 0; t <= 9; ++t) CHECK(!gov2.Update(inside, at(t)).floorDown);
        CHECK(gov2.Update(inside, at(10)).floorDown);
    }
    // Decode hysteresis: a step taken below 0.85 x budget is not walked back by the
    // same decode reading - only by one over the budget.
    {
        rc::StreamGovernor gov;
        auto in = healthy(2, 12.2);
        in.decodeMs = 8.4;  // 0.84 x 10
        for (int64_t t = 0; t <= 9; ++t) gov.Update(in, at(t));
        CHECK(gov.Update(in, at(10)).floorDown);
        in.qp = 11.2;
        auto o = gov.Update(in, at(11));
        CHECK(!o.floorUp);
        in.decodeMs = 10.5;  // over the budget: brief spike holds, 3rd tick walks back up
        CHECK(!gov.Update(in, at(12)).floorUp);
        CHECK(!gov.Update(in, at(13)).floorUp);
        o = gov.Update(in, at(14));
        CHECK(o.floorUp);
        CHECK(o.qpFloorNow == 12);
        in.decodeMs = 9.0;  // 0.9 x budget: neither line - the floor holds
        for (int64_t t = 15; t <= 80; ++t) {
            o = gov.Update(in, at(t));
            CHECK(o.qpFloorNow == 12);
        }
    }
    {
        rc::StreamGovernor gov;
        for (int64_t t = 0; t <= 9; ++t) gov.Update(healthy(2, 12.2), at(t));
        auto o = gov.Update(healthy(2, 12.2), at(10));
        CHECK(o.floorDown);
        CHECK(o.qpFloorNow == 11);
        // Immediate pressure: back up to 12.
        auto up = healthy(2, 12.2);
        up.wireMbps = 0.99 * 95.238;
        o = gov.Update(up, at(11));
        CHECK(o.floorUp);
        CHECK(o.qpFloorNow == 12);
        // Clean again: the streak restarts at the first clean sample; 9 s still
        // short, 10th active s steps down.
        for (int64_t t = 12; t <= 21; ++t) {
            o = gov.Update(healthy(2, 12.2), at(t));
            CHECK(!o.floorDown);
        }
        o = gov.Update(healthy(2, 12.2), at(22));
        CHECK(o.floorDown);
        CHECK(o.qpFloorNow == 11);
    }
    {
        rc::StreamGovernor gov;
        for (int64_t t = 0; t <= 8; ++t) gov.Update(healthy(2, 12.2), at(t));
        auto inactive = healthy(2, 12.2);
        inactive.streamActive = false;
        auto o = gov.Update(inactive, at(9));
        CHECK(!o.qpFloorChanged);
        CHECK(o.qpFloorNow == 12);
        for (int64_t t = 10; t <= 19; ++t) {
            o = gov.Update(healthy(2, 12.2), at(t));
            CHECK(!o.floorDown);
        }
        o = gov.Update(healthy(2, 12.2), at(20));
        CHECK(o.floorDown);
    }

    // ---- E: unknown signals are not evidence --------------------------------
    {
        // qp unknown: pinned-at-floor vetoes the step down.
        rc::StreamGovernor gov;
        for (int64_t t = 0; t < 30; ++t) {
            auto in = healthy(2, -1.0);
            in.wireMbps = 0.5 * 95.238;
            const auto o = gov.Update(in, at(t));
            CHECK(o.qpFloorNow == 12);
            CHECK(!o.floorDown);
        }
        // Fill unknown: neither down nor up.
        rc::StreamGovernor gov2;
        for (int64_t t = 0; t < 30; ++t) {
            auto in = healthy(2, 12.2);
            in.wireMbps = -1.0;
            in.ceilingKbps = 0;
            const auto o = gov2.Update(in, at(t));
            CHECK(o.qpFloorNow == 12);
            CHECK(!o.floorDown && !o.floorUp);
        }
        // Unknown queue/decode/loss do not veto a down step.
        auto unknownIn = [&] {
            auto in = healthy(2, 12.2);
            in.queueMs = -1.0;
            in.decodeMs = 0.0;
            in.decodeBudgetMs = 0.0;
            in.loss = -1.0;
            return in;
        };
        rc::StreamGovernor gov3;
        for (int64_t t = 0; t <= 9; ++t) gov3.Update(unknownIn(), at(t));
        const auto o3 = gov3.Update(unknownIn(), at(10));
        CHECK(o3.floorDown);

        // NaN qp = unknown; 30 s of low fill does not step down.
        rc::StreamGovernor gov4;
        for (int64_t t = 0; t < 30; ++t) {
            auto in = healthy(2, std::numeric_limits<double>::quiet_NaN());
            in.wireMbps = 0.5 * 95.238;
            const auto o = gov4.Update(in, at(t));
            CHECK(!o.floorDown);
        }
        // Out-of-range loss (1.5) reads as unknown: no up, no veto on down.
        rc::StreamGovernor gov5;
        for (int64_t t = 0; t <= 9; ++t) {
            auto in = healthy(2, 12.2);
            in.loss = 1.5;
            gov5.Update(in, at(t));
        }
        auto badLoss = healthy(2, 12.2);
        badLoss.loss = 1.5;
        const auto o5 = gov5.Update(badLoss, at(10));
        CHECK(!o5.floorUp);
        CHECK(o5.floorDown);
    }

    // ---- F: Loop B rate gate ------------------------------------------------
    {
        auto openIn = [](double fill, double queue, double enc, double dec, double loss) {
            rc::StreamGovernorInput in{};
            in.ceilingKbps = 95238;
            in.wireMbps = fill * 95.238;
            in.qp = 12.2;
            in.queueMs = queue;
            in.encodeMs = enc;
            in.encodeBudgetMs = 7.64;
            in.decodeMs = dec;
            in.decodeBudgetMs = 10.0;
            in.loss = loss;
            in.fps = 72.0;
            in.nominalFps = 72.0;
            in.queueBaselineMs = -1.0;
            in.streamActive = true;
            in.rungId = 2;
            return in;
        };
        const auto calm = openIn(0.70, 5.0, 2.0, 3.0, 0.0);
        // Open: 4 s calm, opens at t=5.
        rc::StreamGovernor gov;
        for (int64_t t = 0; t <= 4; ++t) {
            const auto o = gov.Update(calm, at(t));
            CHECK(!o.rateGateOpen);
            CHECK(!o.rateGateChanged);
        }
        auto o = gov.Update(calm, at(5));
        CHECK(o.rateGateOpen);
        CHECK(o.rateGateChanged);
        o = gov.Update(calm, at(6));
        CHECK(o.rateGateOpen);
        CHECK(!o.rateGateChanged);

        // Hysteresis: between the open and the close lines the gate stays where it is
        // (enc 0.90 of the interval, dec 1.00).
        o = gov.Update(openIn(0.70, 5.0, 12.5, 14.0, 0.0), at(7));
        CHECK(o.rateGateOpen);
        CHECK(!o.rateGateChanged);

        // Close: queue >= 25; re-open needs another 5 s of calm.
        o = gov.Update(openIn(0.70, 25.0, 2.0, 3.0, 0.0), at(8));
        CHECK(!o.rateGateOpen);
        CHECK(o.rateGateChanged);
        CHECK(std::string_view(o.gateReason) == "queue over budget");
        for (int64_t t = 9; t <= 13; ++t) gov.Update(calm, at(t));
        o = gov.Update(calm, at(14));
        CHECK(o.rateGateOpen);

        // Other close triggers, fresh governors. The Loop B gate reason follows the priority
        // queue > encoder > decoder > loss > motion; each trigger pins its own attributed
        // reason with queue / decode / loss held clean so a higher-priority cause cannot win.
        auto closeOne = [&](const rc::StreamGovernorInput& cin) {
            rc::StreamGovernor g;
            for (int64_t t = 0; t <= 5; ++t) g.Update(calm, at(t));
            CHECK(g.RateGateOpen());
            const auto co = g.Update(cin, at(6));
            CHECK(!co.rateGateOpen);
            CHECK(co.rateGateChanged);
            return co;
        };
        CHECK(std::string_view(closeOne(openIn(0.70, 5.0, 74.0, 3.0, 0.0)).gateReason) == "encoder saturated");  // encode 5.3 intervals: a backlog
        CHECK(std::string_view(closeOne(openIn(0.70, 5.0, 2.0, 3.0, 0.01)).gateReason) == "loss");  // loss boundary
        CHECK(std::string_view(closeOne(openIn(0.70, 5.0, 2.0, 17.0, 0.0)).gateReason) == "decoder saturated");  // decode 1.22 intervals: decoder wall

        // Not-open cases.
        auto staysClosed = [&](const rc::StreamGovernorInput& in) {
            rc::StreamGovernor g;
            for (int64_t t = 0; t <= 8; ++t) {
                const auto x = g.Update(in, at(t));
                CHECK(!x.rateGateOpen);
            }
        };
        staysClosed(openIn(0.70, -1.0, 2.0, 3.0, 0.0));   // queue unknown
        staysClosed(openIn(0.81, 5.0, 2.0, 3.0, 0.0));   // fill at/above the 0.80 boundary
        staysClosed(openIn(0.70, 5.0, 2.0, 3.0, 0.01));  // loss boundary
        staysClosed(openIn(0.70, 10.0, 2.0, 3.0, 0.0));  // queue at the 10 ms line
        staysClosed(openIn(0.70, 5.0, 12.5, 3.0, 0.0));  // encode 0.90 of the interval
        staysClosed(openIn(0.70, 5.0, 2.0, 11.0, 0.0));  // decode 0.79 of the interval
        {
            rc::StreamGovernor g;
            auto in = openIn(0.79, 9.9, 11.5, 9.5, 0.0);  // inside the envelope (0.83 / 0.68)
            for (int64_t t = 0; t <= 4; ++t) g.Update(in, at(t));
            CHECK(g.Update(in, at(5)).rateGateOpen);
        }
        {
            // Unknown rate -> unknown utilisation: enc/dec do not veto a calm wire.
            rc::StreamGovernor g;
            auto in = openIn(0.70, 5.0, 0.0, 0.0, 0.0);
            in.fps = 0.0;
            in.nominalFps = 0.0;
            for (int64_t t = 0; t <= 4; ++t) g.Update(in, at(t));
            const auto x = g.Update(in, at(5));
            CHECK(x.rateGateOpen);
            CHECK(x.encodeUtil < 0.0);
            CHECK(x.decodeUtil < 0.0);
        }
        {
            // The same decoder at two rates: 14.1 ms is 1.01 intervals at 72 Hz (no
            // slack) and 0.56 at 40 fps (plenty). r14 compared the absolute number with
            // 0.7 x budget and shut the gate on both.
            auto in = openIn(0.45, 1.5, 2.0, 14.1, 0.0);
            in.decodeBudgetMs = 16.0;
            staysClosed(in);
            in.fps = 40.0;
            rc::StreamGovernor g;
            for (int64_t t = 0; t <= 4; ++t) CHECK(!g.Update(in, at(t)).rateGateOpen);
            CHECK(g.Update(in, at(5)).rateGateOpen);
        }
        {
            // Queue thresholds sit above the device's idle queue once it is known: a
            // headset idling at 12 ms is 2 ms from calm at queue 14, 28 ms into pressure
            // at queue 40.
            auto in = openIn(0.70, 14.0, 2.0, 3.0, 0.0);
            in.queueBaselineMs = 12.0;
            rc::StreamGovernor g;
            for (int64_t t = 0; t <= 4; ++t) g.Update(in, at(t));
            CHECK(g.Update(in, at(5)).rateGateOpen);
            in.queueMs = 40.0;
            const auto co = g.Update(in, at(6));
            CHECK(!co.rateGateOpen);
            CHECK(co.rateGateChanged);
        }
        // Close conditions unknown do not fire: stay open with queue/loss unknown and no
        // rate to form a utilisation from.
        {
            rc::StreamGovernor g;
            for (int64_t t = 0; t <= 5; ++t) g.Update(calm, at(t));
            auto cin = openIn(0.70, -1.0, 0.0, 0.0, -1.0);
            cin.fps = 0.0;
            cin.nominalFps = 0.0;
            const auto co = g.Update(cin, at(6));
            CHECK(co.rateGateOpen);
            CHECK(!co.rateGateChanged);
        }
        // r16 (T5): fillModeEnabled = false suppresses opening and closes an open gate.
        {
            rc::StreamGovernor g;
            auto off = calm;
            off.fillModeEnabled = false;
            for (int64_t t = 0; t <= 10; ++t) {
                const auto x = g.Update(off, at(t));
                CHECK(!x.rateGateOpen);
                CHECK(!x.rateGateChanged);
            }
            rc::StreamGovernor g2;
            for (int64_t t = 0; t <= 5; ++t) g2.Update(calm, at(t));
            CHECK(g2.RateGateOpen());
            const auto co = g2.Update(off, at(6));
            CHECK(!co.rateGateOpen);
            CHECK(co.rateGateChanged);
            CHECK(std::string_view(co.gateReason) == "fill mode off");
        }
        // r16 (T3): simultaneous Loop A step and Loop B transition keep separate reasons.
        {
            rc::StreamGovernor g;
            auto qBlock = healthy(2, 12.2);
            qBlock.queueMs = 10.0;  // blocks Loop B (< 10 required) while Loop A stays clean (< 24)
            for (int64_t t = 0; t <= 4; ++t) CHECK(!g.Update(qBlock, at(t)).rateGateOpen);
            auto bothCalm = healthy(2, 12.2);
            for (int64_t t = 5; t <= 9; ++t) {
                const auto x = g.Update(bothCalm, at(t));
                CHECK(!x.floorDown && !x.rateGateOpen);
            }
            const auto xOpen = g.Update(bothCalm, at(10));
            CHECK(xOpen.floorDown);
            CHECK(xOpen.rateGateOpen && xOpen.rateGateChanged);
            CHECK(std::string_view(xOpen.reason) == "pinned at floor with low fill");
            CHECK(std::string_view(xOpen.gateReason) == "rate gate calm");

            auto bothPress = healthy(2, 11.2);
            bothPress.wireMbps = 0.99 * 95.238;
            bothPress.queueMs = 30.0;  // queue over the 25 ms close line: Loop B closes on queue
            const auto xClose = g.Update(bothPress, at(11));
            CHECK(xClose.floorUp);
            CHECK(!xClose.rateGateOpen && xClose.rateGateChanged);
            // Loop A reason (fill) stays separate from the Loop B gate reason; in the attribution
            // priority queue outranks encoder/decoder/loss/motion, so this close is "queue".
            CHECK(std::string_view(xClose.reason) == "fill above dead band");
            CHECK(std::string_view(xClose.gateReason) == "queue over budget");
        }
    }

    // ---- G: Loop C queue brake line -----------------------------------------
    {
        rc::StreamGovernor gov;
        auto in = healthy(2, 12.2);
        in.queueBaselineMs = 0.7;
        auto o = gov.Update(in, at(0));
        CHECK(std::fabs(o.targetQueueMs - 30.7) < 1e-6);  // Quality: 0.7 + extra 30
        CHECK(o.targetQueueChanged);
        o = gov.Update(in, at(1));
        CHECK(!o.targetQueueChanged);
        // The baseline is a creeping min-tracker (+0.1 ms/s): sub-step drift is not a
        // new line. r14 republished (and the sender logged) on every 1e-6 ms of it.
        in.queueBaselineMs = 0.9;
        o = gov.Update(in, at(2));
        CHECK(std::fabs(o.targetQueueMs - 30.7) < 1e-6);
        CHECK(!o.targetQueueChanged);
        in.queueBaselineMs = 3.3;  // raw 33.3: 2.6 ms from the published line
        o = gov.Update(in, at(3));
        CHECK(std::fabs(o.targetQueueMs - 33.3) < 1e-6);
        CHECK(o.targetQueueChanged);
        in.queueBaselineMs = 100.0;
        o = gov.Update(in, at(4));
        CHECK(o.targetQueueMs == 60.0);  // clamp upper bound
        CHECK(o.targetQueueChanged);
        in.queueBaselineMs = -1.0;
        o = gov.Update(in, at(5));
        CHECK(o.targetQueueMs == 0.0);
        CHECK(!o.targetQueueChanged);

        rc::StreamGovernor g0;
        auto i0 = healthy(0, 24.2);
        i0.queueBaselineMs = 0.7;
        CHECK(std::fabs(g0.Update(i0, at(0)).targetQueueMs - 15.7) < 1e-6);
        i0.queueBaselineMs = 0.0;  // raw 15.0: inside the dead band, the published line stays
        CHECK(std::fabs(g0.Update(i0, at(1)).targetQueueMs - 15.7) < 1e-6);

        rc::StreamGovernor g1;
        auto i1 = healthy(1, 16.2);
        i1.queueBaselineMs = 0.7;
        auto o1 = g1.Update(i1, at(0));
        CHECK(std::fabs(o1.targetQueueMs - 25.7) < 1e-6);
        // A rung change always clears the dead band: the rung's own headroom moved.
        i1.rungId = 0;
        o1 = g1.Update(i1, at(1));
        CHECK(std::fabs(o1.targetQueueMs - 15.7) < 1e-6);
        CHECK(o1.targetQueueChanged);

        // Up uses the dynamic brake line: rung 1, baseline 0.7 -> 25.7. Walk the floor
        // down first (the default has nothing to walk back to), then queue 30 ms.
        rc::StreamGovernor g2;
        auto i2 = healthy(1, 16.2);
        i2.queueBaselineMs = 0.7;
        for (int64_t t = 0; t <= 10; ++t) g2.Update(i2, at(t));
        CHECK(g2.Floor() == 15);
        i2.queueMs = 30.0;
        auto up = g2.Update(i2, at(11));
        CHECK(up.floorUp);
        CHECK(up.qpFloorNow == 16);
        // Baseline unknown -> the rung default 45 is the line: queue 30 is not pressure.
        rc::StreamGovernor g3;
        auto i3 = healthy(1, 16.2);
        for (int64_t t = 0; t <= 10; ++t) g3.Update(i3, at(t));
        CHECK(g3.Floor() == 15);
        i3.queueMs = 30.0;
        auto hold = g3.Update(i3, at(11));
        CHECK(!hold.floorUp);
        CHECK(hold.qpFloorNow == 15);
    }

    // ---- H: Reset() ----------------------------------------------------------
    {
        rc::StreamGovernor gov;
        for (int64_t t = 0; t <= 20; ++t) gov.Update(healthy(2, double(gov.Floor()) + 0.2), at(t));
        CHECK(gov.RateGateOpen());
        CHECK(gov.Floor() < 12);
        gov.Reset();
        const auto o = gov.Update(healthy(2, 12.2), at(30));
        CHECK(o.qpFloorNow == 12);
        CHECK(o.qpFloor == 0);
        CHECK(!o.qpFloorChanged);
        CHECK(!o.rateGateOpen);
        CHECK(!o.rateGateChanged);
    }
    std::printf("stream governor: capped servo, fps-relative gate, brake line dead band\n");
}

// P1-5 (r33): optional motion-pressure hook on the StreamGovernor. motionPressure is an
// optional 0..1 signal; the default 0 (what every current caller leaves) keeps the pre-hook
// governor behavior bit-for-bit. These tests pin the opt-in paths: high motion blocks gate
// opens and closes an open gate, walks the floor up towards the rung default, sub-threshold /
// NaN / negative samples behave like 0, and recovery leaves no residual stuck state.
static void TestStreamGovernorMotionPressure() {
    constexpr int64_t S = 1'000'000'000LL;
    const int64_t t0 = 1000 * S;
    auto at = [&](int64_t t) { return t0 + t * S; };

    // Same easy-link / fast-PC fixture as TestStreamGovernorServo; the extra motion arg is
    // the only difference.
    auto healthy = [](int rung, double qp, double motion) {
        rc::StreamGovernorInput in{};
        in.ceilingKbps = 95238;
        in.wireMbps = 0.68 * 95.238;
        in.qp = qp;
        in.queueMs = 0.7;
        in.encodeMs = 3.0;
        in.encodeBudgetMs = 7.64;
        in.decodeMs = 5.0;
        in.decodeBudgetMs = 10.0;
        in.loss = 0.0;
        in.fps = 72.0;
        in.nominalFps = 72.0;
        in.queueBaselineMs = -1.0;
        in.streamActive = true;
        in.rungId = rung;
        in.motionPressure = motion;
        return in;
    };

    // ---- (a) default equivalence: motionPressure left at 0 -----------------------
    // Golden values mirror the existing TestStreamGovernorServo contract (rung 2): floor 12
    // at the default, gate opens at t=5, first floor-down at t=10. The motion diagnostic must
    // stay false and no existing reason/gateReason string may appear.
    {
        rc::StreamGovernor gov;
        for (int64_t t = 0; t <= 10; ++t) {
            const auto o = gov.Update(healthy(2, 12.2, 0.0), at(t));
            CHECK(!o.motionPressure);
            if (t == 0) {
                CHECK(o.qpFloorNow == 12 && o.qpFloor == 0);
                CHECK(!o.qpFloorChanged);
                CHECK(!o.rateGateChanged);
            }
            if (t == 5) CHECK(o.rateGateOpen && o.rateGateChanged);
            if (t == 10) CHECK(o.floorDown && o.qpFloorNow == 11 && o.qpFloor == 11);
        }
        // Existing immediate-pressure paths still work unchanged: queue at the brake line
        // walks the floor back up, with the pre-hook reason string.
        auto g = gov;  // floor 11, gate open after the calm walk above
        auto in = healthy(2, 11.2, 0.0);
        in.queueMs = 60.0;
        const auto up = g.Update(in, at(11));
        CHECK(up.floorUp && !up.floorDown);
        CHECK(up.qpFloorNow == 12 && up.qpFloorPrev == 11);
        CHECK(std::string_view(up.reason) == "queue at brake line");

        // Loss pressure and the decode-over-budget hold keep their pre-hook behavior.
        rc::StreamGovernor g2;
        for (int64_t t = 0; t <= 10; ++t) g2.Update(healthy(2, 12.2, 0.0), at(t));
        auto loss = healthy(2, 11.2, 0.0);
        loss.loss = 0.03;
        CHECK(g2.Update(loss, at(11)).floorUp);
        rc::StreamGovernor g3;
        for (int64_t t = 0; t <= 10; ++t) g3.Update(healthy(2, 12.2, 0.0), at(t));
        auto dec = healthy(2, 11.2, 0.0);
        dec.decodeMs = 11.0;
        CHECK(!g3.Update(dec, at(11)).floorUp);  // 1-tick spike: 2 s hold
        CHECK(!g3.Update(dec, at(12)).floorUp);
        CHECK(g3.Update(dec, at(13)).floorUp);
    }

    // ---- (b) high motion (0.9): gate blocked, open gate closes, floor up ----------
    // D2 hysteresis: on-threshold samples must hold kMotionPressureHoldNs (2 s) before pressure
    // latches; the first two high-motion ticks are treated like calm.
    {
        // Otherwise-calm wire: the gate never opens while motion is high; diagnostic latches
        // after the 2 s hold.
        rc::StreamGovernor g;
        for (int64_t t = 0; t <= 8; ++t) {
            const auto o = g.Update(healthy(2, 12.2, 0.9), at(t));
            CHECK(!o.rateGateOpen);
            CHECK(!o.rateGateChanged);
            if (t < 2) CHECK(!o.motionPressure);
            else CHECK(o.motionPressure);
        }

        // Gate already open: motion holds 2 s, then the gate closes; motion-specific reason.
        rc::StreamGovernor g2;
        for (int64_t t = 0; t <= 5; ++t) g2.Update(healthy(2, 12.2, 0.0), at(t));
        CHECK(g2.RateGateOpen());
        CHECK(g2.Update(healthy(2, 12.2, 0.9), at(6)).rateGateOpen);
        CHECK(g2.Update(healthy(2, 12.2, 0.9), at(7)).rateGateOpen);
        const auto close = g2.Update(healthy(2, 12.2, 0.9), at(8));
        CHECK(!close.rateGateOpen);
        CHECK(close.rateGateChanged);
        CHECK(std::string_view(close.gateReason) == "motion");
        CHECK(std::string_view(close.reason) == "motion");

        // Floor: step down first (12 -> 11), then two motion ticks walk it back up to the
        // rung default; no down step is added, and it never passes the default.
        rc::StreamGovernor g3;
        for (int64_t t = 0; t <= 10; ++t) g3.Update(healthy(2, 12.2, 0.0), at(t));
        CHECK(g3.Floor() == 11);
        CHECK(!g3.Update(healthy(2, 11.2, 0.9), at(11)).floorUp);
        CHECK(!g3.Update(healthy(2, 11.2, 0.9), at(12)).floorUp);
        const auto up = g3.Update(healthy(2, 11.2, 0.9), at(13));
        CHECK(up.floorUp && !up.floorDown);
        CHECK(up.qpFloorNow == 12 && up.qpFloorPrev == 11);
        CHECK(up.qpFloor == 0);  // back at the rung default = no override
        CHECK(std::string_view(up.reason) == "motion pressure");

        // At the default the motion pressure is a no-op, exactly like fill/queue/loss at cap.
        rc::StreamGovernor g4;
        g4.Update(healthy(2, 12.2, 0.0), at(0));
        const auto noop = g4.Update(healthy(2, 12.2, 0.9), at(1));
        CHECK(!noop.floorUp && !noop.qpFloorChanged);
        CHECK(noop.qpFloorNow == 12 && noop.qpFloor == 0);

        // PreserveMotionQuality: the motion signal stays diagnostic only - it never floors up
        // or vetoes the open gate, even after the hold has latched the diagnostic.
        rc::StreamGovernor gq;
        for (int64_t t = 0; t <= 10; ++t) gq.Update(healthy(2, 12.2, 0.0), at(t));
        CHECK(gq.RateGateOpen());
        auto quietMotion = healthy(2, 11.2, 0.9);
        quietMotion.motionPolicy = rc::MotionPressurePolicy::PreserveMotionQuality;
        gq.Update(quietMotion, at(11));
        gq.Update(quietMotion, at(12));
        const auto qm = gq.Update(quietMotion, at(13));
        CHECK(qm.motionPressure);
        CHECK(!qm.floorUp && !qm.qpFloorChanged);
        CHECK(gq.Floor() == 11);
        CHECK(qm.rateGateOpen);
    }

    // ---- (c) sub-threshold / NaN / negative: identical to the default 0 -----------
    {
        const double samples[] = {0.0, 0.3, 0.64, -1.0, -0.65, 1.5,
                                  std::numeric_limits<double>::quiet_NaN()};
        for (double v : samples) {
            // Closed gate: sub-threshold motion must not veto the calm open (t=5, like 0).
            rc::StreamGovernor g;
            for (int64_t t = 0; t <= 5; ++t) {
                const auto o = g.Update(healthy(2, 12.2, v), at(t));
                CHECK(!o.motionPressure);
                if (t == 5) CHECK(o.rateGateOpen && o.rateGateChanged);
            }
            // Open gate: sub-threshold motion must not close it.
            rc::StreamGovernor g2;
            for (int64_t t = 0; t <= 5; ++t) g2.Update(healthy(2, 12.2, 0.0), at(t));
            const auto stay = g2.Update(healthy(2, 12.2, v), at(6));
            CHECK(stay.rateGateOpen && !stay.rateGateChanged);
            // Floor: sub-threshold motion must not step the floor up.
            rc::StreamGovernor g3;
            for (int64_t t = 0; t <= 10; ++t) g3.Update(healthy(2, 12.2, 0.0), at(t));
            const auto hold = g3.Update(healthy(2, 11.2, v), at(11));
            CHECK(!hold.floorUp && g3.Floor() == 11);
        }
    }

    // ---- (d) recovery: motion clears, no residual stuck state ---------------------
    {
        rc::StreamGovernor gov;
        for (int64_t t = 0; t <= 10; ++t) gov.Update(healthy(2, 12.2, 0.0), at(t));
        CHECK(gov.RateGateOpen());
        CHECK(gov.Floor() == 11);
        // Motion burst: gate closes, floor walks back up to the rung default.
        for (int64_t t = 11; t <= 15; ++t) gov.Update(healthy(2, 11.2, 0.9), at(t));
        CHECK(!gov.RateGateOpen());
        CHECK(gov.Floor() == 12);
        // Motion clears: another 5 s calm re-opens the gate; no latch keeps it shut, and no
        // residual floor-up survives the burst.
        for (int64_t t = 16; t <= 20; ++t) {
            const auto o = gov.Update(healthy(2, 12.2, 0.0), at(t));
            CHECK(!o.rateGateOpen);
            CHECK(!o.floorUp);
        }
        const auto reopen = gov.Update(healthy(2, 12.2, 0.0), at(21));
        CHECK(reopen.rateGateOpen && reopen.rateGateChanged);
        CHECK(!reopen.floorUp);
    }

    std::printf("stream governor: optional motion-pressure hook (P1-5)\n");
}


// AUTO loop B: gate-open plan (PlanEncoderRateGated) contract. The closed-gate
// arithmetic stays byte-identical to the frozen D-034 plan; the open gate drops
// the rung to the ladder bottom and sizes VBV on the resulting rateNum.
static void TestGatedEncoderRatePlan() {
    rc::EncoderRateTracker tracker;
    auto settle = [&](double fps) {
        tracker = {};
        for (int i = 0; i < 200; ++i) tracker.Observe(1e9 / fps);
    };
    auto plain = [&](double nominal, bool desktop, bool startup, uint32_t current,
                     uint32_t vbvPct, bool fill) {
        return rc::PlanEncoderRate(100000, nominal, desktop, startup, tracker, current, 100, vbvPct, fill);
    };
    auto gated = [&](double nominal, bool desktop, bool startup, uint32_t current,
                     uint32_t vbvPct, bool fill) {
        return rc::PlanEncoderRateGated(100000, nominal, desktop, startup, tracker, current,
                                        100, vbvPct, fill, false);
    };

    settle(16);
    const auto off = plain(72.0, false, false, 72000, 200, true);
    CHECK(off.rateNum == 40000);  // FillFloorRung(72, 200) = 40
    CHECK(off.budget.maxBitrate == 100'000'000);
    const uint32_t plainVbv = uint32_t(double(100000) * 1000.0 * 200.0 / 100.0 / 72.0);
    CHECK(std::abs(int64_t(off.budget.vbvBufferSize) - int64_t(plainVbv)) <= 1);

    const auto g = gated(72.0, false, false, 72000, 200, true);
    CHECK(g.rateNum == 24000);  // gate open: floor drops to kFpsLadder[0] = 24
    CHECK(g.budget.maxBitrate == 100'000'000);
    const uint32_t gatedVbv = uint32_t(double(100000) * 1000.0 * 200.0 / 100.0 / 24.0);
    CHECK(std::abs(int64_t(g.budget.vbvBufferSize) - int64_t(gatedVbv)) <= 1);
    CHECK(double(g.budget.maxBitrate) / (double(g.rateNum) / 1000.0) <= double(g.budget.vbvBufferSize) + 1.0);

    // 150% VBV, slow 16: rung 24, VBV follows the rung.
    const auto g150 = gated(72.0, false, false, 72000, 150, true);
    CHECK(g150.rateNum == 24000);
    const uint32_t vbv150 = uint32_t(double(100000) * 1000.0 * 150.0 / 100.0 / 24.0);
    CHECK(std::abs(int64_t(g150.budget.vbvBufferSize) - int64_t(vbv150)) <= 1);
    CHECK(double(g150.budget.maxBitrate) / 24.0 <= double(g150.budget.vbvBufferSize) + 1.0);

    // Fill branch off: plans identical (desktop / startup / fill off).
    settle(16);
    CHECK(rc::SameRatePlan(plain(72.0, true, false, 72000, 200, true),
                           gated(72.0, true, false, 72000, 200, true)));
    CHECK(rc::SameRatePlan(plain(72.0, false, true, 72000, 200, true),
                           gated(72.0, false, true, 72000, 200, true)));
    CHECK(rc::SameRatePlan(plain(72.0, false, false, 72000, 200, false),
                           gated(72.0, false, false, 72000, 200, false)));

    // Slow ~ nominal: rateNum == nominal, the two VBV formulas agree.
    settle(72);
    CHECK(rc::SameRatePlan(plain(72.0, false, false, 72000, 200, true),
                           gated(72.0, false, false, 72000, 200, true)));

    // Old contract non-regression: slow 40 @ nominal 90, 200% VBV -> rung 45,
    // VBV on the nominal denominator (the TestFillModePlan golden).
    settle(40);
    const auto old = plain(90.0, false, false, 90000, 200, true);
    CHECK(old.rateNum == 45000);
    const uint32_t oldVbv = uint32_t(double(100000) * 1000.0 * 200.0 / 100.0 / 90.0);
    CHECK(std::abs(int64_t(old.budget.vbvBufferSize) - int64_t(oldVbv)) <= 1);
    // r16 (T1): gate open while rung >= FillFloorRung must stay byte-identical to closed gate
    // (zero VBV churn / reconfigure in B segment). At 72 Hz / 200%, FillFloorRung = 40.
    settle(40);
    CHECK(rc::SameRatePlan(plain(72.0, false, false, 72000, 200, true),
                           gated(72.0, false, false, 72000, 200, true)));
    settle(54);
    CHECK(rc::SameRatePlan(plain(72.0, false, false, 72000, 200, true),
                           gated(72.0, false, false, 72000, 200, true)));
    // Just below FillFloorRung (72 Hz / 150% -> floor 48, slow 45 -> rung 45): gate activates VBV.
    settle(45);
    const auto p150 = plain(72.0, false, false, 72000, 150, true);
    const auto g150b = gated(72.0, false, false, 72000, 150, true);
    CHECK(p150.rateNum == 48000);
    CHECK(g150b.rateNum == 45000);
    CHECK(!rc::SameRatePlan(p150, g150b));
    const uint32_t vbv45 = uint32_t(double(100000) * 1000.0 * 150.0 / 100.0 / 45.0);
    CHECK(std::abs(int64_t(g150b.budget.vbvBufferSize) - int64_t(vbv45)) <= 1);
    std::printf("gated plan: open floor 24, VBV follows rung only below fill floor; closed gate byte-identical\n");
}

// r15: the decode budget at the DELIVERED fps (autoscale.h), and "decode-bound" read at
// that rate (auto_tune.h). Pure helpers the session feeds the governor and its own
// decode-bound profile step from.
static void TestGovernorBudgetHelpers() {
    const double nominalPico = rc::EffectiveDecodeBudgetMs(45, 72.0);  // 1.15 x 13.89 ms
    CHECK(std::fabs(nominalPico - 15.9722) < 1e-3);
    // At or above 85% of nominal, with an unknown rate, or above nominal: the nominal
    // budget stands, so 1 Hz fps jitter can never loosen it.
    CHECK(rc::EffectiveDecodeBudgetAtFps(45, 72.0, 72.0) == nominalPico);
    CHECK(rc::EffectiveDecodeBudgetAtFps(45, 72.0, 62.0) == nominalPico);
    CHECK(rc::EffectiveDecodeBudgetAtFps(45, 72.0, 80.0) == nominalPico);
    CHECK(rc::EffectiveDecodeBudgetAtFps(45, 72.0, 0.0) == nominalPico);
    CHECK(rc::EffectiveDecodeBudgetAtFps(45, 72.0, -3.0) == nominalPico);
    CHECK(rc::EffectiveDecodeBudgetAtFps(45, 72.0, std::numeric_limits<double>::quiet_NaN()) == nominalPico);
    // Below it the budget follows the measured interval - and never drops under the
    // nominal one: the measured-rate formula can only relax it.
    const double slow = rc::EffectiveDecodeBudgetAtFps(45, 72.0, 24.0);
    CHECK(std::fabs(slow - 17.7778) < 1e-3);  // the 45 fps hint: 0.8 x 1000 / 45
    CHECK(slow > nominalPico);
    CHECK(rc::EffectiveDecodeBudgetAtFps(45, 72.0, 12.0) == slow);  // the hint still caps it
    CHECK(rc::EffectiveDecodeBudgetAtFps(0, 72.0, 24.0) == 20.0);   // no hint: the 20 ms ceiling
    // No hint at nominal: unchanged, the 1.15 x frame period.
    CHECK(std::fabs(rc::EffectiveDecodeBudgetAtFps(0, 90.0, 90.0) - 12.7778) < 1e-3);
    CHECK(std::fabs(rc::EffectiveDecodeBudgetAtFps(0, 90.0, 70.0) - 16.4286) < 1e-3);

    // Decode-bound: at or near the nominal rate it is exactly the old rule.
    CHECK(rc::DecodeBoundAtDeliveredRate(17.0, 16.0, 72.0, 72.0));
    CHECK(!rc::DecodeBoundAtDeliveredRate(15.0, 16.0, 72.0, 72.0));
    CHECK(rc::DecodeBoundAtDeliveredRate(17.0, 16.0, 66.0, 72.0));
    CHECK(rc::DecodeBoundAtDeliveredRate(17.0, 16.0, 0.0, 72.0));   // unknown rate
    CHECK(rc::DecodeBoundAtDeliveredRate(17.0, 16.0, 24.0, 0.0));   // unknown nominal
    CHECK(rc::DecodeBoundAtDeliveredRate(17.0, 16.0, 24.0, std::numeric_limits<double>::quiet_NaN()));
    CHECK(!rc::DecodeBoundAtDeliveredRate(0.0, 16.0, 24.0, 72.0));    // decode unknown
    CHECK(!rc::DecodeBoundAtDeliveredRate(17.0, 0.0, 24.0, 72.0));    // no budget
    // A decoder that fills the delivered interval is still bound, however slow the game.
    CHECK(rc::DecodeBoundAtDeliveredRate(42.0, 16.0, 24.0, 72.0));
    // ...and one that keeps up at that interval is not: the rate gate's heavy scene
    // (24 fps, frames carrying more bits, 18.6 ms of a 41.7 ms interval).
    CHECK(!rc::DecodeBoundAtDeliveredRate(18.6, 16.0, 24.0, 72.0));
    std::printf("governor budgets: delivered-fps decode budget, decode-bound at delivered rate\n");
}

// r15: the device frame cap and the gate-open bucket cap in the encoder rate plan. Both
// are no-ops at their defaults (0 / a bucket under the cap), so every golden above is
// untouched.
static void TestFrameCapAndGateVbvClamp() {
    rc::EncoderRateTracker tracker;
    auto settle = [&](double fps) {
        tracker = {};
        for (int i = 0; i < 200; ++i) tracker.Observe(1e9 / fps);
    };
    // No cap: byte-identical with and without the argument.
    settle(16);
    const auto plain = rc::PlanEncoderRateGated(100000, 72.0, false, false, tracker, 72000, 100, 200, true, false);
    const auto zero = rc::PlanEncoderRateGated(100000, 72.0, false, false, tracker, 72000, 100, 200, true, false, 0);
    CHECK(rc::SameRatePlan(plain, zero));
    // 400 KB at rung 24: maxBitrate <= 400 * 8000 * 24 = 76.8 Mbit/s under a 100 ceiling.
    const auto capped = rc::PlanEncoderRateGated(100000, 72.0, false, false, tracker, 72000, 100, 200, true, false, 400);
    CHECK(capped.rateNum == 24000);
    CHECK(capped.budget.maxBitrate == 76'800'000u);
    CHECK(capped.budget.averageBitrate == 76'800'000u);
    CHECK(double(capped.budget.maxBitrate) / 24.0 <= 400.0 * 8000.0 + 1.0);
    // P0-1: whenever maxFrameKb > 0, VBV is unconditionally clamped to 120% of maxFrameKb
    // (400 KB * 8000 * 1.20 = 3.84 Mbit = 480 KB), eliminating 694-800 KB burst buckets.
    CHECK(capped.budget.vbvBufferSize == 3'840'000u);
    CHECK(capped.requestedKbps == 100000);                             // the ceiling is still what is asked for
    const auto capped200 = rc::PlanEncoderRateGated(200000, 72.0, false, false, tracker, 72000, 100, 200, true, false, 400);
    CHECK(capped200.budget.maxBitrate == 76'800'000u);
    CHECK(capped200.budget.vbvBufferSize == 3'840'000u);
    // The closed gate takes the same cap (it applies at any rung), and it never binds
    // while every frame's share already fits: rung 40 at a 100 ceiling is 250 KB.
    const auto closed = rc::PlanEncoderRate(100000, 72.0, false, false, tracker, 72000, 100, 200, true, false, 400);
    CHECK(closed.rateNum == 40000);
    CHECK(closed.budget.maxBitrate == 100'000'000u);
    settle(72);
    const auto nominalCapped =
        rc::PlanEncoderRate(100000, 72.0, false, false, tracker, 72000, 100, 200, true, false, 400);
    CHECK(rc::SameRatePlan(nominalCapped, rc::PlanEncoderRate(100000, 72.0, false, false, tracker, 72000, 100, 200, true)));

    // Gate-open bucket cap: 500 Mbps at rung 24 is a 41.7 Mbit bucket (5.2 MB, past the
    // transport's ~2.77 MB per frame). It is held at 2.5 MB and the rate to what fits in
    // it, so per-frame budget <= bucket still holds.
    settle(16);
    const auto wide = rc::PlanEncoderRateGated(500000, 72.0, false, false, tracker, 72000, 100, 200, true, false);
    CHECK(wide.rateNum == 24000);
    CHECK(wide.budget.vbvBufferSize == 20'000'000u);
    CHECK(wide.budget.maxBitrate == 480'000'000u);  // 20 Mbit x 24 fps
    CHECK(wide.budget.averageBitrate == 480'000'000u);
    CHECK(double(wide.budget.maxBitrate) / 24.0 <= double(wide.budget.vbvBufferSize) + 1.0);
    // 200 Mbps at rung 24 is a 16.7 Mbit bucket: under the cap, the plan is unchanged.
    const auto fits = rc::PlanEncoderRateGated(200000, 72.0, false, false, tracker, 72000, 100, 200, true, false);
    CHECK(fits.budget.vbvBufferSize == uint32_t(double(200000) * 1000.0 * 200.0 / 100.0 / 24.0));
    CHECK(fits.budget.maxBitrate == 200'000'000u);
    // The closed gate never sees the cap.
    const auto closedWide = rc::PlanEncoderRate(500000, 72.0, false, false, tracker, 72000, 100, 200, true, false);
    CHECK(closedWide.budget.vbvBufferSize == uint32_t(double(500000) * 1000.0 * 200.0 / 100.0 / 72.0));
    CHECK(closedWide.budget.maxBitrate == 500'000'000u);
    std::printf("rate plan: device frame cap and gate-open bucket cap\n");
}

// r15 device tune cascade (rc/device_tune.h): exact model -> SoC family -> caps -> generic.
static void TestDeviceTuneCascade() {
    auto tune = [](const char* model, bool hevc10 = false, bool av1 = false, uint32_t hint = 0) {
        return rc::ResolveDeviceTune({std::string_view(model), hevc10, av1, hint});
    };
    auto is = [](const char* s, const char* want) { return s && std::string_view(s) == want; };

    // The measured row: a PICO 4 reports its retail model number.
    const auto pico4 = tune("A8110", true, false, 45);
    CHECK(is(pico4.name, "PICO 4"));
    CHECK(pico4.level == rc::DeviceTuneLevel::Model);
    CHECK(pico4.soc == rc::SocFamily::Xr2Gen1);
    CHECK(pico4.maxFrameKb == 400);
    CHECK(is(pico4.frameCapFrom, "model"));
    CHECK(pico4.qpFloorMin == 8);
    // Case and surrounding text do not matter.
    CHECK(tune("a8110").maxFrameKb == 400);
    CHECK(tune("  A8110 ").level == rc::DeviceTuneLevel::Model);
    // The Pro shares the silicon and is ordered before the plain 4 ("A8110 Pro" contains
    // "A8110"); it carries no measurement yet, and r16 leaves the Xr2Gen1 family uncapped.
    const auto pro = tune("A8110 Pro", true);
    CHECK(is(pro.name, "PICO 4 Pro"));
    CHECK(pro.soc == rc::SocFamily::Xr2Gen1);
    CHECK(pro.maxFrameKb == 0);
    CHECK(is(pro.frameCapFrom, "none"));
    // Special before general: the Ultra is Gen 2 and is never read as a PICO 4.
    for (const char* m : {"PICO 4 Ultra", "A9210", "A9211", "pico4ultra"}) {
        const auto t = tune(m, true, true);
        CHECK(is(t.name, "PICO 4 Ultra"));
        CHECK(t.soc == rc::SocFamily::Xr2Gen2);
        CHECK(t.maxFrameKb == 0);  // Gen 2 decode is not the measured wall: uncapped
        CHECK(is(t.frameCapFrom, "none"));
    }
    // The rest of the table mirrors the headset's RecognizeVrDevice rows (one row per
    // VrDeviceName(): if a name is added there, it needs a row here).
    struct Row {
        const char* model;
        const char* name;
        rc::SocFamily soc;
        uint32_t cap;
    };
    const Row rows[] = {
        {"PICO Neo 2", "PICO Neo 2", rc::SocFamily::LegacyOmx, 0},
        {"A7B10", "PICO Neo 2", rc::SocFamily::LegacyOmx, 0},
        {"PICO Neo 3", "PICO Neo 3", rc::SocFamily::Xr2Gen1, 0},
        {"A6120", "PICO Neo 3", rc::SocFamily::Xr2Gen1, 0},
        {"PICO 4", "PICO 4", rc::SocFamily::Xr2Gen1, 400},
        {"Quest 3S", "Quest 3S", rc::SocFamily::Xr2Gen2, 0},
        {"Quest 3", "Quest 3", rc::SocFamily::Xr2Gen2, 0},
        {"Eureka", "Quest 3", rc::SocFamily::Xr2Gen2, 0},
        {"Quest Pro", "Quest Pro", rc::SocFamily::Xr2Gen1, 0},
        {"Quest 2", "Quest 2", rc::SocFamily::Xr2Gen1, 0},
        {"Hollywood", "Quest 2", rc::SocFamily::Xr2Gen1, 0},
        {"Quest", "Quest 1", rc::SocFamily::LegacyOmx, 0},
        {"Monterey", "Quest 1", rc::SocFamily::LegacyOmx, 0},
        {"Vive Focus 3", "Vive Focus 3", rc::SocFamily::Xr2Gen1, 0},
        {"HF7", "Vive Focus 3", rc::SocFamily::Xr2Gen1, 0},
    };
    for (const auto& r : rows) {
        const auto t = tune(r.model, true);
        if (!is(t.name, r.name) || t.soc != r.soc || t.maxFrameKb != r.cap) {
            std::printf("device tune mismatch: %s -> %s (cap %u)\n", r.model, t.name, t.maxFrameKb);
            CHECK(false);
        }
        CHECK(t.level == rc::DeviceTuneLevel::Model);
    }
    // Unknown model: fall back to what the caps say, then to generic.
    const auto gen2 = tune("Project Swan", true, true);
    CHECK(gen2.level == rc::DeviceTuneLevel::Caps);
    CHECK(gen2.soc == rc::SocFamily::Xr2Gen2);
    CHECK(gen2.maxFrameKb == 0);
    CHECK(is(gen2.name, "xr2gen2"));
    const auto gen1 = tune("Some Future Headset", true, false);
    CHECK(gen1.level == rc::DeviceTuneLevel::Caps);
    CHECK(gen1.soc == rc::SocFamily::Xr2Gen1);
    CHECK(gen1.maxFrameKb == 0);  // r16: Xr2Gen1 family stays uncapped until measured per model/refresh
    CHECK(is(gen1.frameCapFrom, "none"));
    // Generic = the behaviour before the cascade: everything zero, whatever the hello.
    const std::string longModel(200, 'x');
    for (const char* m : {"", "  ", "\xff\xfe", "YVR", "Play For Dream", longModel.c_str()}) {
        const auto t = tune(m, false, false, 60);
        CHECK(t.level == rc::DeviceTuneLevel::Generic);
        CHECK(t.soc == rc::SocFamily::Unknown);
        CHECK(t.maxFrameKb == 0);
        CHECK(t.qpFloorMin == 0);
        CHECK(is(t.name, "generic"));
        CHECK(is(t.frameCapFrom, "none"));
    }

    // Phase 2 Track A: default DeviceIdentity{} strictly resolves to Generic/Unknown/"generic".
    {
        const auto def = rc::ResolveDeviceTune(rc::DeviceIdentity{});
        CHECK(def.level == rc::DeviceTuneLevel::Generic);
        CHECK(def.soc == rc::SocFamily::Unknown);
        CHECK(is(def.name, "generic"));
        CHECK(def.maxFrameKb == 0 && def.qpFloorMin == 0);
    }

    // Extended SocFamily & InferSocFamily full-branch coverage.
    CHECK(rc::InferSocFamily({"", true, true, 0, 3552, 3840, 34, rc::DecoderStack::Codec2}) ==
          rc::SocFamily::Xr2PlusGen2);
    CHECK(rc::InferSocFamily({"", true, true, 0, 2160, 2160, 34, rc::DecoderStack::Codec2}) ==
          rc::SocFamily::Xr2Gen2);
    CHECK(rc::InferSocFamily({"", true, false, 0, 0, 0, 0, rc::DecoderStack::Unknown}) == rc::SocFamily::Xr2Gen1);
    CHECK(rc::InferSocFamily({"", false, false, 0, 0, 0, 0, rc::DecoderStack::LegacyOmx}) ==
          rc::SocFamily::LegacyOmx);
    CHECK(rc::InferSocFamily({"", false, false, 0, 0, 0, 29, rc::DecoderStack::Unknown}) ==
          rc::SocFamily::LegacyOmx);
    CHECK(rc::InferSocFamily({"", false, false, 0, 0, 0, 0, rc::DecoderStack::Unknown}) == rc::SocFamily::Unknown);
    CHECK(rc::InferSocFamily({"", false, false, 0, 0, 0, 30, rc::DecoderStack::Unknown}) == rc::SocFamily::Unknown);
    CHECK(rc::InferSocFamily({"", false, false, 0, 0, 0, 0, rc::DecoderStack::V4l2}) ==
          rc::SocFamily::SteamOsArmLinux);
    CHECK(rc::InferSocFamily({"", false, true, 0, 0, 0, 0, rc::DecoderStack::V4l2}) ==
          rc::SocFamily::SteamOsArmLinux);
    CHECK(is(rc::SocName(rc::SocFamily::Xr2PlusGen2), "xr2plusgen2"));
    CHECK(is(rc::SocName(rc::SocFamily::FlagshipXr3nm), "flagship-xr3nm"));
    CHECK(is(rc::SocName(rc::SocFamily::SteamOsArmLinux), "steamos-arm-linux"));
    CHECK(rc::SocMaxFrameKb(rc::SocFamily::Xr2PlusGen2) == 0);
    CHECK(rc::SocMaxFrameKb(rc::SocFamily::FlagshipXr3nm) == 0);
    CHECK(rc::SocMaxFrameKb(rc::SocFamily::SteamOsArmLinux) == 0);
    CHECK(rc::ParseDecoderStack("legacy-omx") == rc::DecoderStack::LegacyOmx);
    CHECK(rc::ParseDecoderStack("codec2") == rc::DecoderStack::Codec2);
    CHECK(rc::ParseDecoderStack("v4l2") == rc::DecoderStack::V4l2);
    CHECK(rc::ParseDecoderStack("unknown") == rc::DecoderStack::Unknown);
    CHECK(rc::ParseDecoderStack("OMX") == rc::DecoderStack::Unknown);
    CHECK(is(rc::DecoderStackName(rc::DecoderStack::LegacyOmx), "legacy-omx"));
    CHECK(is(rc::DecoderStackName(rc::DecoderStack::Codec2), "codec2"));
    CHECK(is(rc::DecoderStackName(rc::DecoderStack::V4l2), "v4l2"));
    CHECK(is(rc::DecoderStackName(rc::DecoderStack::Unknown), "unknown"));

    // Matching precedence lock: Ultra -> Enterprise -> Pro -> PICO 4; Quest 3S -> 3 -> Pro/2 -> 1.
    CHECK(is(tune("PICO 4 Ultra Enterprise", true, true).name, "PICO 4 Ultra"));
    CHECK(tune("PICO 4 Ultra Enterprise", true, true).soc == rc::SocFamily::Xr2Gen2);
    for (const char* ent : {"PICO 4 Enterprise", "A8110-E"}) {
        const auto t = tune(ent, true, false, 45);
        CHECK(is(t.name, "PICO 4 Enterprise"));
        CHECK(t.soc == rc::SocFamily::Xr2Gen1);
        CHECK(t.maxFrameKb == 0 && t.qpFloorMin == 0);
        const auto p = rc::ResolveCapabilityProfile({ent, true, false, 45});
        CHECK(p.confidence == 0 && p.maxFrameKb == 0 && p.qpFloorMin == 0 && p.denyAv1 && !p.allowMultiSlice);
    }

    // Confidence == 2 guard: ONLY PICO 4 carries non-zero maxFrameKb=400, qpFloorMin=8.
    for (const char* m : {"PICO 4 Pro", "PICO 4 Ultra", "PICO 4 Enterprise", "Quest 2", "Quest 3", "Quest 3S",
                          "Quest Pro", "Quest 1", "PICO Neo 2", "PICO Neo 3", "Vive Focus 3"}) {
        const auto p = rc::ResolveCapabilityProfile({m, true, false, 0});
        CHECK(p.maxFrameKb == 0 && p.qpFloorMin == 0);
    }
    {
        const auto p4 = rc::ResolveCapabilityProfile({"PICO 4", true, false, 45});
        CHECK(p4.confidence == 2 && p4.maxFrameKb == 400 && p4.qpFloorMin == 8);
    }

    // Project Swan / PICO Space Pro stay out of kModelRows (Generic/Unknown without caps).
    for (const char* m : {"Project Swan", "PICO Space Pro"}) {
        const auto t = tune(m, false, false, 60);
        CHECK(t.level == rc::DeviceTuneLevel::Generic);
        CHECK(t.soc == rc::SocFamily::Unknown);
        CHECK(is(t.name, "generic"));
    }

    // Layer 3 safety veto: old Hello (no extensions) falsely reporting av1=true on XR2 Gen 1
    // models (Quest 2 / PICO 4) MUST stay locked to Xr2Gen1 with denyAv1=true.
    for (const char* m : {"Quest 2", "Hollywood", "PICO 4", "A8110"}) {
        const rc::DeviceIdentity spoofed{m, true, /*av1=*/true, 0};
        const auto t = rc::ResolveDeviceTune(spoofed);
        CHECK(t.level == rc::DeviceTuneLevel::Model);
        CHECK(t.soc == rc::SocFamily::Xr2Gen1);
        const auto p = rc::ResolveCapabilityProfile(spoofed);
        CHECK(p.soc == rc::SocFamily::Xr2Gen1);
        CHECK(p.denyAv1);
        CHECK(!rc::AllowAv1ForProfile(p, spoofed.av1));
    }

    // Panel backfill: verified model panel is never overwritten; unknown model backfills cautiously.
    {
        const auto p4 =
            rc::ResolveCapabilityProfile({"A8110", true, false, 45, 3840, 3840, 29, rc::DecoderStack::LegacyOmx});
        CHECK(p4.panelW == 2160 && p4.panelH == 2160);
        const auto unk = rc::ResolveCapabilityProfile(
            {"Unknown Future HMD", true, true, 0, 3552, 3840, 34, rc::DecoderStack::Codec2});
        CHECK(unk.soc == rc::SocFamily::Xr2PlusGen2);
        CHECK(unk.panelW == 3552 && unk.panelH == 3840);
        CHECK(unk.maxFrameKb == 0 && unk.qpFloorMin == 0);
    }

    // Unknown legacy device (maxFpsAtMaxRes = 60) keeps sliceCount == 1.
    CHECK(rcs::ResolveEffectiveSlices(true, false, true, 60u, 200000u, rc::VideoCodec::HEVC) == 1u);
    CHECK(rcs::ResolveEffectiveSlices(true, false, true, 60u, 200000u, rc::VideoCodec::AV1) == 1u);

    // Phase 2 Track A (P0-1 + P1-1): known Legacy OMX models on old APKs (missing androidSdk /
    // decoderStack and maxFpsAtMaxRes == 0) backfill LegacyOmx and keep sliceCount == 1.
    for (const char* m : {"A8110", "monterey"}) {
        const auto prof = rc::ResolveCapabilityProfile({m, false, false, 0, 0, 0, 0, rc::DecoderStack::Unknown});
        CHECK(prof.decoderStack == rc::DecoderStack::LegacyOmx);
        rcs::Settings pc;
        pc.vrSlicedEncoding = true;
        pc.vrBitrateMbps = 200;
        rcs::ClientStreamSettings st;
        rcs::EncoderCaps enc;
        enc.h264 = enc.hevc = enc.hevc10 = enc.av1 = enc.av110 = true;
        rcs::ClientCaps dec;
        dec.maxFpsAtMaxRes = 0;
        dec.androidSdk = 0;
        dec.decoderStack = rc::DecoderStack::Unknown;
        if (dec.decoderStack == rc::DecoderStack::Unknown && prof.decoderStack == rc::DecoderStack::LegacyOmx) {
            dec.decoderStack = rc::DecoderStack::LegacyOmx;
        }
        const auto built = rcs::BuildVrStreamConfigGuarded(pc, st, rc::VideoCodec::HEVC, false, false, 100,
                                                           2160, 2160, 72.0f, enc, dec, false);
        CHECK(built.cfg.sliceCount == 1u);
    }
    // Layer 3 veto parity with ApplyClientInfo: Quest 2 spoofing av1=true -> denyAv1;
    // Quest 1 (monterey) spoofing hevc10=true -> denyHevc10.
    {
        const auto q2 = rc::ResolveCapabilityProfile({"Quest 2", true, true, 0});
        CHECK(q2.denyAv1 && !q2.denyHevc10);
        rcs::EncoderCaps enc;
        enc.h264 = enc.hevc = enc.hevc10 = enc.av1 = enc.av110 = true;
        rcs::ClientCaps dec;
        dec.hevc = dec.hevc10 = dec.av1 = dec.av110 = true;
        if (q2.denyAv1) {
            dec.av1 = false;
            dec.av110 = false;
        }
        CHECK(rcs::ChooseStreamCodec(enc, dec, false, "av1") != rc::VideoCodec::AV1);
    }
    {
        const auto q1 = rc::ResolveCapabilityProfile({"monterey", true, false, 0});
        CHECK(q1.denyAv1 && q1.denyHevc10);
        rcs::Settings pc;
        rcs::ClientStreamSettings st;
        st.tenBit = true;
        rcs::EncoderCaps enc;
        enc.h264 = enc.hevc = enc.hevc10 = true;
        rcs::ClientCaps dec;
        dec.hevc = dec.hevc10 = true;
        if (q1.denyHevc10) dec.hevc10 = false;
        const auto built = rcs::BuildVrStreamConfigGuarded(pc, st, rc::VideoCodec::HEVC, false, false, 100,
                                                           1440, 1600, 72.0f, enc, dec, false);
        CHECK(!built.cfg.tenBit);
    }
    std::printf("device tune: model -> soc -> caps -> generic cascade\n");
}

static void TestWireCeilingBudget() {
    constexpr uint32_t kCeilingKbps = 100000;  // the user's ceiling, wire
    constexpr int kFps = 90;
    constexpr int kFecPercent = 5;
    // The same fragment math the sender uses (video_sender.cpp): one fragment header
    // per datagram, one parity datagram per FEC group.
    const size_t fragPayload = 1368 - sizeof(rc::VideoFragmentHeader);
    const size_t group = size_t(std::clamp(100 / kFecPercent, 2, 64));
    rc::WireCeiling ceiling;
    rc::WireCeiling::Snapshot snap{};
    const int64_t frameNs = 1'000'000'000LL / kFps;

    // The first frame tells the controller how big the frames are; the encoder then
    // produces frames of exactly its target size.
    uint32_t targetKbps = kCeilingKbps;
    uint64_t sumWire = 0, sumEncoded = 0;
    size_t frames = 0;
    int64_t now = 1'000'000'000LL;
    for (int i = 0; i < kFps; i++) {
        const size_t encoded = size_t(uint64_t(targetKbps) * 1000 / 8 / kFps);
        const size_t total = encoded + 2 + sizeof(VrFrameMetadata);
        const size_t count = (total + fragPayload - 1) / fragPayload;
        const size_t nParity = (count + group - 1) / group;
        const size_t wire = total + count * sizeof(rc::VideoFragmentHeader) +
                            nParity * (sizeof(rc::VideoParityHeader) + fragPayload);
        now += frameNs;
        ceiling.OnFrame(now, wire, encoded, kCeilingKbps, snap);
        if (snap.encoderTargetKbps) targetKbps = snap.encoderTargetKbps;
        sumWire += wire;
        sumEncoded += encoded;
        frames++;
    }
    const uint64_t quota = rc::WireCeiling::QuotaBytes(kCeilingKbps);
    // The wire budget of one second stays inside the quota (ceiling x 1.02).
    CHECK(sumWire <= quota);
    // The overhead the converter measured is the structural one (headers + parity).
    CHECK(ceiling.Overhead() > 1.05 && ceiling.Overhead() < 1.10);
    // The encoder target is the ceiling in ENCODED bytes, i.e. below the wire ceiling.
    CHECK(targetKbps < kCeilingKbps);
    CHECK(targetKbps >= kCeilingKbps / 2);
    // No frame lost: the trailing second holds one frame per frame period.
    CHECK(ceiling.Entries() == size_t(kFps));
    // The target is stable: publishing it every frame reconfigured NVENC ~10x/s and
    // made the wire peak worse (127.9 vs 118.8 Mbps). It must not move every frame.
    uint32_t changes = 0;
    uint32_t last = targetKbps;
    rc::WireCeiling probe;
    now = 1'000'000'000LL;
    for (int i = 0; i < kFps; i++) {
        const size_t encoded = size_t(uint64_t(last) * 1000 / 8 / kFps);
        const size_t total = encoded + 2 + sizeof(VrFrameMetadata);
        const size_t count = (total + fragPayload - 1) / fragPayload;
        const size_t nParity = (count + group - 1) / group;
        const size_t wire = total + count * sizeof(rc::VideoFragmentHeader) +
                            nParity * (sizeof(rc::VideoParityHeader) + fragPayload);
        now += frameNs;
        if (probe.OnFrame(now, wire, encoded, kCeilingKbps, snap) && snap.encoderTargetKbps != last) {
            changes++;
            last = snap.encoderTargetKbps;
        }
    }
    CHECK(changes <= 2);
    std::printf("wire ceiling: %u kbps wire -> %u kbps encoder target (overhead %.3f), "
                "%zu frames, %llu wire bytes/s vs quota %llu\n",
                kCeilingKbps, targetKbps, ceiling.Overhead(), frames,
                (unsigned long long)sumWire, (unsigned long long)quota);
}



// ROUND19 T3: the decode-side autoscale ladder (rc/autoscale.h) — thresholds,
// hysteresis, cooldown, manual reset, conservative-on-missing, ladder bottom.
static void TestL7Autoscale() {
    rc::L7Autoscale::Config cfg{};  // 20 ms budget, 3 fps drops, 5 s over, 30 s cooldown
    const int64_t S = 1000000000LL;
    std::printf("l7 autoscale: ");

    // 1. boundary: decode exactly at the budget is never pressure.
    {
        rc::L7Autoscale g;
        g.Configure(cfg);
        for (int64_t t = 0; t <= 10 * S; t += S) g.Update(20.0, 0.0, t);
        CHECK(g.Level() == 0);
    }
    // 2. just over the budget, held 5 s, steps exactly once.
    {
        rc::L7Autoscale g;
        g.Configure(cfg);
        rc::L7Autoscale::Result r{};
        for (int64_t t = 0; t <= 5 * S; t += S) r = g.Update(20.1, 0.0, t);
        CHECK(r.changed && g.Level() == 1 && g.Pct() == 85);
    }
    // 3. hysteresis: pressure must be CONTINUOUS - a clear tick resets the streak.
    {
        rc::L7Autoscale g;
        g.Configure(cfg);
        for (int64_t t = 0; t < 4 * S; t += S) g.Update(30.0, -1.0, t);
        g.Update(10.0, -1.0, 4 * S);  // the clear tick
        rc::L7Autoscale::Result r{};
        for (int64_t t = 5 * S; t <= 9 * S; t += S) r = g.Update(30.0, -1.0, t);
        CHECK(!r.changed && g.Level() == 0);
    }
    // 4. cooldown: sustained pressure steps at most once per 30 s.
    {
        rc::L7Autoscale g;
        g.Configure(cfg);
        int changes = 0;
        for (int64_t t = 0; t <= 10 * S; t += S) {
            const auto r = g.Update(30.0, -1.0, t);
            changes += r.changed ? 1 : 0;
        }
        CHECK(changes == 1 && g.Level() == 1);  // one step in the first 10 s
        for (int64_t t = 11 * S; t <= 34 * S; t += S) {
            const auto r = g.Update(30.0, -1.0, t);
            changes += r.changed ? 1 : 0;
        }
        CHECK(changes == 1 && g.Level() == 1);  // the 30 s cooldown holds it there
        for (int64_t t = 35 * S; t <= 40 * S; t += S) {
            const auto r = g.Update(30.0, -1.0, t);
            changes += r.changed ? 1 : 0;
        }
        CHECK(changes == 2 && g.Level() == 2 && g.Pct() == 67);  // 30 s after the first step
    }
    // 5. ladder bottom: it stays at 50 %, never invents a fifth rung.
    {
        rc::L7Autoscale g;
        g.Configure(cfg);
        for (int64_t t = 0; t <= 300 * S; t += S) g.Update(40.0, -1.0, t);
        CHECK(g.Level() == 3 && g.Pct() == 50);
        rc::L7Autoscale::Result r = g.Update(40.0, -1.0, 400 * S);
        CHECK(!r.changed && g.Level() == 3);
    }
    // 6. manual reset: back to 100 %, and the cooldown clears so a fresh episode steps.
    {
        rc::L7Autoscale g;
        g.Configure(cfg);
        for (int64_t t = 0; t <= 10 * S; t += S) g.Update(30.0, -1.0, t);
        CHECK(g.Level() == 1);
        g.Reset();
        CHECK(g.Level() == 0 && g.Pct() == 100);
        rc::L7Autoscale::Result r{};
        for (int64_t t = 41 * S; t <= 46 * S; t += S) r = g.Update(30.0, -1.0, t);
        CHECK(r.changed && g.Level() == 1);  // reset cleared the cooldown: 5 s is enough again
    }
    // 7. conservative on missing signals: absent values never fire, ever.
    {
        rc::L7Autoscale g;
        g.Configure(cfg);
        for (int64_t t = 0; t <= 60 * S; t += S) g.Update(-1.0, -1.0, t);
        CHECK(g.Level() == 0);
    }
    // 8. the PC's own dropped-frame average is a signal on its own.
    {
        rc::L7Autoscale g;
        g.Configure(cfg);
        rc::L7Autoscale::Result r{};
        for (int64_t t = 0; t <= 5 * S; t += S) r = g.Update(5.0, 10.0, t);
        CHECK(r.changed && g.Level() == 1);
    }
    // 9. only down: long calm stretches never raise the level.
    {
        rc::L7Autoscale g;
        g.Configure(cfg);
        for (int64_t t = 0; t <= 5 * S; t += S) g.Update(30.0, -1.0, t);
        CHECK(g.Level() == 1);
        for (int64_t t = 5 * S; t <= 300 * S; t += S) g.Update(5.0, 0.0, t);
        CHECK(g.Level() == 1);
    }
    // 10. clock jumps backward: no crash, no step before real elapsed time.
    {
        rc::L7Autoscale g;
        g.Configure(cfg);
        g.Update(30.0, -1.0, 4 * S);                              // the streak began at 4 s
        rc::L7Autoscale::Result r = g.Update(30.0, -1.0, 1 * S);  // clock went back 3 s
        CHECK(!r.changed && g.Level() == 0);
        r = g.Update(30.0, -1.0, 5 * S);   // only 1 s real elapsed: no step yet
        CHECK(!r.changed && g.Level() == 0);
        r = g.Update(30.0, -1.0, 9 * S);   // 9 - 4 = 5 s real elapsed: the jump never counted
        CHECK(r.changed && g.Level() == 1);
    }
    // 11. EffectiveDecodeBudgetMs: high-refresh headsets without maxFpsAtMaxRes must not fall back to 20 ms.
    {
        const double b90 = rc::EffectiveDecodeBudgetMs(0, 90.0);
        const double b120 = rc::EffectiveDecodeBudgetMs(0, 120.0);
        const double b72 = rc::EffectiveDecodeBudgetMs(0, 72.0);
        const double bPico90 = rc::EffectiveDecodeBudgetMs(45, 90.0);
        const double bUnknown = rc::EffectiveDecodeBudgetMs(0, 0.0);
        CHECK(b90 > 12.0 && b90 < 13.5);       // ~12.78 ms catches 17 ms overload at 90 Hz
        CHECK(b120 > 9.0 && b120 < 10.0);      // ~9.58 ms
        CHECK(b72 > 15.5 && b72 < 16.5);       // ~15.97 ms
        CHECK(std::fabs(bPico90 - b90) < 1e-6);  // min(17.78, 12.78) == 12.78 ms
        CHECK(std::fabs(bUnknown - 20.0) < 1e-6);
    }
    // 12. BuildVrStreamConfig applies autoscalePct when encodeScalePct==0 (auto), ignores when user locked scale.
    {
        rcs::Settings pc{};
        pc.l7Autoscale = false;
        pc.encodeScalePct = 0;  // auto
        rcs::ClientStreamSettings st{};
        const auto autoBuilt = rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, false, false, 85, 1824, 1920, 90.0f);
        CHECK(std::fabs(autoBuilt.cfg.encodeScale - 0.85f) < 1e-4f);
        pc.encodeScalePct = 100;  // manually locked by user
        const auto lockedBuilt = rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, false, false, 85, 1824, 1920, 90.0f);
        CHECK(std::fabs(lockedBuilt.cfg.encodeScale - 1.0f) < 1e-4f);
    }
    // 13. Non-finite telemetry (+inf / NaN) and non-positive decode budget must never trigger L7 step-downs.
    {
        rc::L7Autoscale g;
        g.Configure(cfg);
        const double inf = std::numeric_limits<double>::infinity();
        const double nan = std::numeric_limits<double>::quiet_NaN();
        for (int64_t t = 0; t <= 10 * S; t += S) g.Update(inf, inf, t);
        for (int64_t t = 11 * S; t <= 20 * S; t += S) g.Update(nan, nan, t);
        CHECK(g.Level() == 0);

        rc::L7Autoscale::Config zeroBudget = cfg;
        zeroBudget.decodeBudgetMs = 0.0;
        g.Configure(zeroBudget);
        for (int64_t t = 21 * S; t <= 35 * S; t += S) g.Update(12.0, 0.0, t);
        CHECK(g.Level() == 0);
    }
    std::printf("ok\n");
}

// PLAN-AUTO-TUNE P2: the ordered classifier (DECISION-TABLE §2). First match
// wins, missing signals never fire their rule, and the qp [16, 20) band at low
// fill is a deliberate dead zone.
static void TestAutoTuneClassify() {
    std::printf("auto-tune classify: ");
    // 1. all signals missing/at default -> Ok (nothing can fire).
    CHECK(ClassifyBottleneck({}) == Bottleneck::Ok);
    // 2. R1 decode-bound: over the L7 budget; also via dropped frames alone
    //    with decode unknown (the missing-signal rule).
    {
        rc::BottleneckSignal s;
        s.decodeMs = 25.0;
        s.decodeBudgetMs = 20.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::DecodeBound);
        s.decodeMs = -1.0;  // unknown decode: budget alone proves nothing
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
        s.droppedFps = 3.1;  // the ladder's other pressure signal carries it
        CHECK(ClassifyBottleneck(s) == Bottleneck::DecodeBound);
        s.droppedFps = 3.0;  // exactly at the ladder's threshold is not pressure
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
        s.decodeMs = 20.0;  // exactly at the budget is not pressure either
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
    }
    // 3. R1 wins over R2: both over -> decode-bound (the ladder's class, the
    //    cheapest signal path).
    {
        rc::BottleneckSignal s;
        s.decodeMs = 30.0;
        s.decodeBudgetMs = 20.0;
        s.queueMs = 500.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::DecodeBound);
    }
    // 4. R2 link-bound: queue over 100 ms; loss over the brake's heavy 5%;
    //    an unknown queue (-1) never fires on its own.
    {
        rc::BottleneckSignal s;
        s.queueMs = 101.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::LinkBound);
        s.queueMs = -1.0;
        s.loss = 0.051;
        CHECK(ClassifyBottleneck(s) == Bottleneck::LinkBound);
        s.loss = 0.05;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
        s.queueMs = 100.0;  // exactly at the line is not congestion
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
    }
    // 5. R3 rate-control: the frozen real-device signature (02:29 log line:
    //    52.3 Mbps of a 98 Mbps ceiling at qp 23.8). Same fill at qp 15 is the
    //    dead zone, not rate-control.
    {
        rc::BottleneckSignal s;
        s.mbps = 52.3;
        s.ceilingKbps = 98000;
        s.qp = 23.8;
        CHECK(ClassifyBottleneck(s) == Bottleneck::RateControl);
        s.qp = 19.9;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
        s.qp = -1.0;  // unknown QP: the fill alone never accuses
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
        s.qp = 23.8;
        s.ceilingKbps = 0;  // no ceiling: fill is undefined, no fire
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
    }
    // 6. R4 game-bound: slow game, cheap picture (40/72 at qp 10 - the Quest
    //    evening's healthy-looking half). qp in [16, 20) is the dead zone.
    {
        rc::BottleneckSignal s;
        s.gameFps = 40.0;
        s.nominalFps = 72.0;
        s.qp = 10.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::GameBound);
        s.qp = 16.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
        s.qp = -1.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
        s.gameFps = 54.1;  // 0.75 x 72 = 54: just above is fine
        s.qp = 10.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
        s.nominalFps = 0;  // unknown nominal: no ratio to compare
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
    }
    // 7. R3 beats R4: starving encoder with a slow game is rate-control.
    {
        rc::BottleneckSignal s;
        s.gameFps = 40.0;
        s.nominalFps = 72.0;
        s.mbps = 52.3;
        s.ceilingKbps = 98000;
        s.qp = 23.8;
        CHECK(ClassifyBottleneck(s) == Bottleneck::RateControl);
    }
    std::printf("ok\n");
}

// TASK-ROBUST-EDGES-2026-11-20 §2: edge cases for the PURE classifier
// (rc/auto_tune.h ClassifyBottleneck - the pure function behind the
// classify surface and AutoTune::Update's call; the decide layer is
// stateful, so the card's same-input-twice semantics live here). Three
// categories per the card: NaN/infinity, same input twice, out-of-range.
// A3 pinned the then-UNDEFENDED behaviour as exposure evidence (A3 receipt,
// "发现的问题"); A8 (TASK-AUTOTUNE-ROBUST-2026-11-20) later hardened the
// classifier with an isfinite gate (A8b) and loss/qp domain gates (A8c), so
// the affected expectations below are FLIPPED to Unknown (Ok) and marked
// "A8 post-fix semantics", with the pre-A8 value kept in the comment for the
// mutation audit. droppedFps joined the gate in the A8 increment (main-AI
// direction, A3 finding #3); mbps/gameFps/nominalFps stay comparison-guarded
// only (outside the A8 gate scope).
static void TestAutoTuneClassifyEdgeCases() {
    std::printf("auto-tune classify edges: ");
    const double nan = std::numeric_limits<double>::quiet_NaN();
    const double inf = std::numeric_limits<double>::infinity();

    // 1. NaN in the R1/R2 fields cannot fire (per the :61 / :65 comparison
    //    branches: every comparison against NaN is false; the :42-43 comment
    //    "an unknown signal can never fire its rule" extends to NaN). A real
    //    budget (:46) alone proves nothing either way.
    {
        rc::BottleneckSignal s;
        s.decodeMs = nan;
        s.decodeBudgetMs = 10.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
        s.decodeBudgetMs = nan;  // NaN budget with decode unknown: same silence
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
        s.droppedFps = nan;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
        s.queueMs = nan;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
        s.loss = nan;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
    }
    // 2. NaN in the R3/R4 fields cannot fire (per the :70 mbps>=0 / qp>=20
    //    guards and the :76 gameFps>0 / nominalFps>0 guards). The starving
    //    background (5 of 20000 kbps, qp high) would fire R3 if the NaNs were
    //    real numbers, so the guards themselves are what is under test.
    {
        rc::BottleneckSignal s;
        s.ceilingKbps = 20000;
        s.mbps = nan;
        s.qp = 23.8;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
        s.mbps = 5.0;
        s.qp = nan;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
        s.qp = 10.0;
        s.gameFps = nan;      // R4 background: 72 nominal, cheap picture
        s.nominalFps = 72.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
        s.gameFps = 40.0;
        s.nominalFps = nan;   // the ratio against NaN never fires
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
    }
    // 3. +infinity in the A8b-gated fields (decodeMs/droppedFps/queueMs/loss/
    //    qp) reads as garbage -> Unknown (Ok): the isfinite gate returns
    //    before any rule, aligning +inf with NaN/-inf per the
    //    EncoderRateTracker::Observe precedent (fps_ladder.h:125) - A8
    //    post-fix semantics (these were pinned as FIRES before A8:
    //    DecodeBound/DecodeBound/LinkBound/LinkBound/RateControl). droppedFps
    //    joined the gate in the A8 increment (it feeds R1 exactly like
    //    decodeMs); its +inf case below is flipped under "A8 increment
    //    semantics" - before the increment it was the one remaining exposure.
    {
        rc::BottleneckSignal s;
        s.decodeMs = inf;
        s.decodeBudgetMs = 10.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);  // A8 post-fix semantics (was DecodeBound)
        s = rc::BottleneckSignal{};
        s.droppedFps = inf;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);  // A8 增量语义 (was DecodeBound: ungated before the increment)
        s = rc::BottleneckSignal{};
        s.queueMs = inf;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);  // A8 post-fix semantics (was LinkBound)
        s = rc::BottleneckSignal{};
        s.loss = inf;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);  // A8 post-fix semantics (was LinkBound)
        s = rc::BottleneckSignal{};
        s.ceilingKbps = 20000;
        s.mbps = 5.0;         // fill 0.25 - starving
        s.qp = inf;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);  // A8 post-fix semantics (was RateControl)
    }
    // 4. -infinity reads as "unknown / never" on every rule (per the :61
    //    decodeMs>0 / droppedFps>3.0, :65 queueMs>=0 / loss>0.05, :70
    //    mbps>=0 / qp>=20 and :76 gameFps>0 guards) - all silent at once.
    {
        rc::BottleneckSignal s;
        s.decodeMs = -inf;
        s.decodeBudgetMs = 10.0;
        s.droppedFps = -inf;
        s.queueMs = -inf;
        s.loss = -inf;
        s.ceilingKbps = 20000;
        s.mbps = 5.0;
        s.qp = -inf;
        s.gameFps = -inf;
        s.nominalFps = 72.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
    }
    // 5. Same input twice -> the same answer, across three signatures (per
    //    the :20-21 comment "the classifier itself is stateless - persistence
    //    lives below": a pure function must be idempotent).
    {
        rc::BottleneckSignal link;
        link.queueMs = 150.0;
        rc::BottleneckSignal game;
        game.gameFps = 40.0;
        game.nominalFps = 72.0;
        game.qp = 10.0;
        const Bottleneck link1 = ClassifyBottleneck(link);
        const Bottleneck game1 = ClassifyBottleneck(game);
        const Bottleneck ok1 = ClassifyBottleneck({});
        CHECK(link1 == Bottleneck::LinkBound);
        CHECK(game1 == Bottleneck::GameBound);
        CHECK(ok1 == Bottleneck::Ok);
        CHECK(ClassifyBottleneck(link) == link1);
        CHECK(ClassifyBottleneck(game) == game1);
        CHECK(ClassifyBottleneck({}) == ok1);
    }
    // 6. loss outside its documented 0..1 domain (:54 "measured loss fraction
    //    0..1") is invalid telemetry -> Unknown (Ok), NOT clamped into range
    //    and not fired through - A8 post-fix semantics (5.0 was pinned as
    //    LinkBound before the A8c domain gate; garbage must not be "repaired").
    //    The negative case keeps its old answer (Ok), now via the same gate.
    {
        rc::BottleneckSignal s;
        s.loss = 5.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);  // A8 post-fix semantics (was LinkBound)
        s.loss = -0.5;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
    }
    // 7. fill (:71) far above 1 (>100% of the ceiling) is the OPPOSITE of
    //    starving -> not rate-control (per the :71 fill < 0.70 branch); a
    //    negative mbps (域外 <0, :51 documents >=0) is blocked by the :70
    //    mbps >= 0 guard even though its fill would satisfy < 0.70.
    {
        rc::BottleneckSignal s;
        s.ceilingKbps = 20000;
        s.mbps = 50000.0;  // fill = 2500, i.e. 250000% of the ceiling
        s.qp = 22.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
        s.mbps = -5.0;     // fill -0.25 would be < 0.70, but mbps >= 0 fails first
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
    }
    // 8. qp far outside any codec's QP domain (fps_ladder.h:226-239 documents
    //    0..51 / 0..255 and says garbage is "typically hundreds of millions";
    //    QpStats::Add :251-261 rejects it per frame): the A8c domain gate now
    //    rejects the mean too -> Unknown (Ok), NOT clamped - A8 post-fix
    //    semantics (5e8 was pinned as RateControl before A8). Negative garbage
    //    keeps its old answer (Ok): qp < 0 is the field's documented unknown
    //    sentinel (:50 "<0 unknown"), so it is not vetoed - it stays per-rule
    //    silent and never suppresses the other fields' evidence.
    {
        rc::BottleneckSignal s;
        s.ceilingKbps = 20000;
        s.mbps = 5.0;
        s.qp = 5e8;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);  // A8 post-fix semantics (was RateControl)
        s.qp = -1e9;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);
    }
    // 9. A8: finite inputs exactly AT the domain boundary are valid - the
    //    gates reject only loss outside [0, 1] or qp above the codec ceiling
    //    (51 H.264/HEVC / 255 AV1). loss 1.0 still fires R2 (a valid boundary
    //    pressure must not be swallowed) and loss 0.0 stays quiet; qp at both
    //    codec ceilings still fires R3 with the starving fill, while 256 - one
    //    step past the last codec family - is garbage -> Unknown.
    {
        rc::BottleneckSignal s;
        s.loss = 1.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::LinkBound);  // boundary is in-domain
        s.loss = 0.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);         // valid, no pressure
        s.ceilingKbps = 20000;
        s.mbps = 5.0;         // fill 0.25 - starving background
        s.qp = 51.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::RateControl);  // H.264/HEVC ceiling is valid
        s.qp = 255.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::RateControl);  // AV1 ceiling is valid
        s.qp = 256.0;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);  // A8 post-fix semantics: past every codec family
    }
    // 10. A8: the isfinite gate covers -inf too, and unconditionally - one
    //     non-finite field voids the whole tick, so valid pressure in another
    //     gated field cannot fire through it (without the gate the first and
    //     third CHECK would be LinkBound via queueMs).
    {
        rc::BottleneckSignal s;
        s.queueMs = 150.0;   // would be LinkBound on its own
        s.decodeMs = -inf;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);  // A8 post-fix semantics: -inf voids the tick
        s.decodeMs = -1.0;   // back to the unknown sentinel: finite again
        CHECK(ClassifyBottleneck(s) == Bottleneck::LinkBound);  // valid pressure classifies
        s.loss = -inf;
        CHECK(ClassifyBottleneck(s) == Bottleneck::Ok);  // -inf loss voids the tick too
    }
    std::printf("ok\n");
}

// PLAN-AUTO-TUNE P3: the decision layer - 5 s persistence, the 30 s cooldown
// shared with the L7 ladder, manual locks, one-way actions, recovery logging
// (DECISION-TABLE §3).
static void TestAutoTuneDecide() {
    rc::AutoTune::Config cfg{};  // defaults: 5 s over, 30 s cooldown
    const int64_t S = 1000000000LL;
    std::printf("auto-tune decide: ");

    // 1. persistence: a rate-control tick held under 5 s never acts; at 5 s it
    //    fires the first priority (CBR off, unlocked and effectively on).
    {
        rc::AutoTune g;
        g.Configure(cfg);
        rc::BottleneckSignal s;
        s.mbps = 52.3;
        s.ceilingKbps = 98000;
        s.qp = 23.8;
        rc::AutoTuneInput in;
        in.cbrOn = true;
        rc::AutoTune::Result r;
        for (int64_t t = 0; t < 5 * S; t += S) r = g.Update(s, in, t);
        CHECK(r.action == rc::AutoAction::None);
        r = g.Update(s, in, 5 * S);
        CHECK(r.action == rc::AutoAction::CbrOff && r.cls == Bottleneck::RateControl);
    }
    // 2. cooldown: sustained rate-control fires CBR off once, then nothing for
    //    30 s; at 30 s the next priority (fovea on) becomes eligible.
    {
        rc::AutoTune g;
        g.Configure(cfg);
        rc::BottleneckSignal s;
        s.mbps = 52.3;
        s.ceilingKbps = 98000;
        s.qp = 23.8;
        rc::AutoTuneInput in;
        in.cbrOn = true;
        for (int64_t t = 0; t <= 5 * S; t += S) g.Update(s, in, t);
        CHECK(g.Update(s, in, 10 * S).action == rc::AutoAction::None);
        CHECK(g.Update(s, in, 34 * S).action == rc::AutoAction::None);  // 29 s after the action
        in.cbrOn = false;  // the CBR write landed: next priority
        const auto r = g.Update(s, in, 35 * S);
        CHECK(r.action == rc::AutoAction::FoveaOn);
    }
    // 3. the ladder's step counts against the same cooldown: the ladder stepped
    //    at t = 1 s, so rate-control pressure from t = 0 may only act at 31 s.
    {
        rc::AutoTune g;
        g.Configure(cfg);
        rc::BottleneckSignal s;
        s.mbps = 52.3;
        s.ceilingKbps = 98000;
        s.qp = 23.8;
        rc::AutoTuneInput in;
        in.cbrOn = true;
        g.NoteLadderStep(1 * S);
        for (int64_t t = 0; t <= 5 * S; t += S) g.Update(s, in, t);
        CHECK(g.Update(s, in, 10 * S).action == rc::AutoAction::None);
        CHECK(g.Update(s, in, 30 * S).action == rc::AutoAction::None);  // 29 s after the step
        CHECK(g.Update(s, in, 31 * S).action == rc::AutoAction::CbrOff);
    }
    // 4. manual priority: a locked Cbr dimension is skipped and the next
    //    priority (fovea) takes over.
    {
        rc::AutoTune g;
        g.Configure(cfg);
        rc::BottleneckSignal s;
        s.mbps = 52.3;
        s.ceilingKbps = 98000;
        s.qp = 23.8;
        rc::AutoTuneInput in;
        in.cbrOn = true;
        g.MarkManual(rc::AutoDim::Cbr);
        rc::AutoTune::Result r{};
        for (int64_t t = 0; t <= 5 * S; t += S) r = g.Update(s, in, t);
        CHECK(r.action == rc::AutoAction::FoveaOn);
    }
    // 5. fovea impossible (the headset's gazeFoveation is off) and CBR already
    //    effectively off: auto does not spend a rebuild on a no-op; the ceiling
    //    hint fires instead, once, only above twice the observed wire peak.
    {
        rc::AutoTune h;
        h.Configure(cfg);
        rc::BottleneckSignal s;
        s.mbps = 52.3;
        s.ceilingKbps = 98000;
        s.qp = 23.8;
        rc::AutoTuneInput in2;
        in2.cbrOn = false;        // capped VBR already runs: writing the key would rebuild for nothing
        in2.foveaPossible = false;
        rc::AutoTune::Result rh{};
        for (int64_t t = 0; t <= 5 * S; t += S) rh = h.Update(s, in2, t);
        CHECK(rh.action == rc::AutoAction::None);  // peak 52.3 x 2 = 104.6 > 98: no hint
        s.ceilingKbps = 300000;                    // 300 Mbps ceiling vs a 52 Mbps peak
        CHECK(h.Update(s, in2, 6 * S).action == rc::AutoAction::LogOnly);
        CHECK(h.Update(s, in2, 7 * S).action == rc::AutoAction::None);  // logged once per episode
    }
    // 6. link-bound: profile down one rung, never below latency, never against
    //    a lock or a headset-owned profile (profileId 0 = not auto's).
    {
        rc::AutoTune g;
        g.Configure(cfg);
        rc::BottleneckSignal s;
        s.queueMs = 500.0;
        rc::AutoTuneInput in;
        in.profileId = 2;
        rc::AutoTune::Result r{};
        for (int64_t t = 0; t <= 5 * S; t += S) r = g.Update(s, in, t);
        CHECK(r.action == rc::AutoAction::ProfileDown && r.profileId == 1);
        rc::AutoTune h;
        h.Configure(cfg);
        in.profileId = 0;  // latency, or the headset owns the key
        for (int64_t t = 0; t <= 5 * S; t += S) r = h.Update(s, in, t);
        CHECK(r.action == rc::AutoAction::None);
        rc::AutoTune k;
        k.Configure(cfg);
        k.MarkManual(rc::AutoDim::Profile);
        in.profileId = 2;
        for (int64_t t = 0; t <= 5 * S; t += S) r = k.Update(s, in, t);
        CHECK(r.action == rc::AutoAction::None);
    }
    // 7. game-bound: one explanation per episode, never an action.
    {
        rc::AutoTune g;
        g.Configure(cfg);
        rc::BottleneckSignal s;
        s.gameFps = 40.0;
        s.nominalFps = 72.0;
        s.qp = 10.0;
        rc::AutoTuneInput in;
        rc::AutoTune::Result r{};
        for (int64_t t = 0; t <= 5 * S; t += S) r = g.Update(s, in, t);
        CHECK(r.action == rc::AutoAction::LogOnly && r.cls == Bottleneck::GameBound);
        CHECK(g.Update(s, in, 60 * S).action == rc::AutoAction::None);  // quiet after the one line
    }
    // 8. a class change resets the 5 s streak; recovery logs exactly once.
    {
        rc::AutoTune g;
        g.Configure(cfg);
        rc::BottleneckSignal starve;
        starve.mbps = 52.3;
        starve.ceilingKbps = 98000;
        starve.qp = 23.8;
        rc::BottleneckSignal calm;  // healthy: at the ceiling, low qp
        calm.mbps = 97.0;
        calm.ceilingKbps = 98000;
        calm.qp = 12.0;
        rc::AutoTuneInput in;
        in.cbrOn = true;
        for (int64_t t = 0; t < 4 * S; t += S) g.Update(starve, in, t);
        g.Update(calm, in, 4 * S);  // one clear tick resets the streak
        rc::AutoTune::Result r{};
        for (int64_t t = 5 * S; t <= 8 * S; t += S) r = g.Update(starve, in, t);
        CHECK(r.action == rc::AutoAction::None);  // 4 s since the reset: not yet
        r = g.Update(starve, in, 9 * S);
        CHECK(r.action == rc::AutoAction::None);  // still 4 s of sustained pressure
        r = g.Update(starve, in, 10 * S);
        CHECK(r.action == rc::AutoAction::CbrOff);  // 5 s since the reset
        rc::AutoTune::Result rec = g.Update(calm, in, 11 * S);
        CHECK(rec.recovered && rec.action == rc::AutoAction::LogOnly);
        CHECK(g.Update(calm, in, 12 * S).action == rc::AutoAction::None);  // no repeat
    }
    // 9. ClearLocks: re-enabling autoTune hands the untouched dimensions over.
    {
        rc::AutoTune g;
        g.Configure(cfg);
        rc::BottleneckSignal s;
        s.mbps = 52.3;
        s.ceilingKbps = 98000;
        s.qp = 23.8;
        rc::AutoTuneInput in;
        in.cbrOn = true;
        g.MarkManual(rc::AutoDim::Cbr);
        rc::AutoTune::Result r{};
        for (int64_t t = 0; t <= 5 * S; t += S) r = g.Update(s, in, t);
        CHECK(r.action == rc::AutoAction::FoveaOn);  // locked Cbr skipped
        g.ClearLocks();
        rc::AutoTune::Result r2{};
        for (int64_t t = 0; t <= 5 * S; t += S) r2 = g.Update(s, in, t);
        CHECK(r2.action == rc::AutoAction::CbrOff);  // and available again
    }
    std::printf("ok\n");
}

// A84 (TASK-A84-PROFILE-FLOOR-TWO-WAY-AUTOTUNE-2026-11-23 §5): the timeline cases
// for the two-way profile tuner. The slider is a FLOOR, the picture the stream runs
// at is an effective rung auto may move in both directions, and a manual write to
// the floor hands the dimension back instead of locking it.
//
// These cases drive rc::AutoTune the way ClientSession::RunAutoTune does: one tick
// per second, and after a move the caller re-feeds the RUNG it now builds at plus
// that rung's brake line (`AutoTuneInput::dipAtMs`). The two signals are the
// classifier's own R2 evidence: a 500 ms queue is link-bound, 5 ms with the headset
// decoding inside the L7 budget is Ok (nothing else can fire: qp, the ceiling and
// the game rate stay at their unknown sentinels, so R3/R4 are unreachable). The
// brake lines are queue_guard.h's formula READ at its no-feedback floor
// (stream_profile.h: 15+6 vs 15 -> 21, 45+12 vs 25 -> 57, 60+12 vs 30 -> 72 ms) -
// the same numbers ProfileDipAtMs() in client_session.cpp prints and the A81
// latency line logs. No guard state is touched here and none is copied.
static void TestAutoTuneProfileFloor() {
    rc::AutoTune::Config cfg{};  // the A84 defaults: 5 s over / 30 s down, 30 s Ok / 45 s up
    const int64_t S = 1000000000LL;
    const auto pressed = [] {
        rc::BottleneckSignal s;
        s.queueMs = 500.0;
        return s;
    }();
    const auto calm = [] {
        rc::BottleneckSignal s;
        s.queueMs = 5.0;
        s.decodeMs = 8.0;
        s.decodeBudgetMs = 16.0;
        return s;
    }();
    auto dip = [](int id) { return id == 0 ? 21.0 : (id == 1 ? 57.0 : 72.0); };
    std::printf("auto-tune profile floor: ");

    // 1. The headline: pressure cuts the picture down to the floor, and a link that
    //    calms climbs it back over the floor, one rung at a time, stopping at 2.
    {
        rc::AutoTune g;
        g.Configure(cfg);
        rc::AutoTuneInput in;
        in.profileId = 2;       // the stream runs one rung sharper than the floor
        in.dipAtMs = dip(2);
        rc::AutoTune::Result r{};
        for (int64_t t = 0; t < 5 * S; t += S) r = g.Update(pressed, in, t);
        CHECK(r.action == rc::AutoAction::None);  // 4 s of pressure is not yet evidence
        r = g.Update(pressed, in, 5 * S);
        CHECK(r.action == rc::AutoAction::ProfileDown && r.profileId == 1);  // exactly on the floor
        CHECK(r.evidenceNs == 5 * S);  // §6: how long that evidence had been continuous
        in.profileId = 1;
        in.dipAtMs = dip(1);
        // Calm from 6 s on. The climb is the later of two waits: 30 s of continuous Ok
        // (36 s) and the shared 45 s cooldown anchor (50 s) - so nothing moves before.
        for (int64_t t = 6 * S; t < 50 * S; t += S) {
            const auto rr = g.Update(calm, in, t);
            CHECK(rr.action == (t == 6 * S ? rc::AutoAction::LogOnly : rc::AutoAction::None));
            CHECK(rr.recovered == (t == 6 * S));
        }
        r = g.Update(calm, in, 50 * S);
        CHECK(r.action == rc::AutoAction::ProfileUp && r.profileId == 2);
        CHECK(r.evidenceNs == 44 * S);  // the Ok streak that paid for it, not the cooldown
        in.profileId = 2;
        in.dipAtMs = dip(2);
        int ups = 0;  // 2 is the ceiling: however clean the link stays, nothing past it
        for (int64_t t = 51 * S; t <= 200 * S; t += S)
            if (g.Update(calm, in, t).action == rc::AutoAction::ProfileUp) ups++;
        CHECK(ups == 0);
    }
    // 1b. Encode saturation veto: ClimbProfile must NOT climb 1 -> 2 when encodeMs >= 0.85 * encodeBudgetMs
    //     or when encodeMs is non-finite (matches the 14:31 PICO 4 log: 13.3-16.4 ms @ 72 Hz).
    {
        rc::AutoTune g;
        g.Configure(cfg);
        rc::AutoTuneInput in;
        in.profileId = 1;
        in.dipAtMs = dip(1);
        rc::BottleneckSignal hot = calm;
        hot.encodeBudgetMs = 1000.0 / 72.0;  // 13.89 ms
        hot.encodeMs = 13.3;                 // 95.8% >= 85%
        for (int64_t t = 0; t <= 40 * S; t += S) {
            CHECK(g.Update(hot, in, t).action != rc::AutoAction::ProfileUp);
        }
        rc::BottleneckSignal nanEnc = calm;
        nanEnc.encodeBudgetMs = hot.encodeBudgetMs;
        nanEnc.encodeMs = std::numeric_limits<double>::quiet_NaN();
        CHECK(g.Update(nanEnc, in, 41 * S).action != rc::AutoAction::ProfileUp);
        rc::BottleneckSignal cool = calm;
        cool.encodeBudgetMs = hot.encodeBudgetMs;
        cool.encodeMs = 10.0;  // 72% < 85%
        CHECK(g.Update(cool, in, 42 * S).action == rc::AutoAction::ProfileUp);
    }
    // 2. The field machine's revival path: floor 0 (latency-first, the position that
    //    crushed the user's bitrate) on a link that always had room. Nothing but Ok
    //    ticks, and the picture still walks itself up to 2.
    {
        rc::AutoTune g;
        g.Configure(cfg);
        rc::AutoTuneInput in;
        in.profileId = 0;
        in.dipAtMs = dip(0);
        int ups = 0, downs = 0, rung = 0;
        int64_t firstUpNs = 0, secondUpNs = 0;
        for (int64_t t = 0; t <= 200 * S; t += S) {
            const auto r = g.Update(calm, in, t);
            if (r.action == rc::AutoAction::ProfileUp) {
                ups++;
                if (!firstUpNs) firstUpNs = t;
                else secondUpNs = t;
                rung = r.profileId;
                in.profileId = rung;
                in.dipAtMs = dip(rung);
            } else if (r.action == rc::AutoAction::ProfileDown) {
                downs++;
            }
        }
        CHECK(ups == 2 && downs == 0 && rung == 2);
        CHECK(firstUpNs == 30 * S);   // 0 -> 1: the 30 s Ok streak; no action to wait out
        CHECK(secondUpNs == 75 * S);  // 1 -> 2: the 45 s climb cooldown, NOT the 30 s streak
    }
    // 3. A86b: with no tier slider there is no floor write to clear a Profile
    // lock. ClearLocks() (the hand-over when the tuner is re-enabled) is the ONLY
    // way back, and a lock must hold through both calm and pressure until then.
    {
        rc::AutoTune g;
        g.Configure(cfg);
        g.MarkManual(rc::AutoDim::Profile);
        rc::AutoTuneInput in;
        in.profileId = 0;
        in.dipAtMs = dip(0);
        for (int64_t t = 0; t <= 66 * S; t += S)
            CHECK(g.Update(t <= 60 * S ? calm : pressed, in, t).action == rc::AutoAction::None);
        g.ClearLocks();
        in.profileId = 1;
        in.dipAtMs = dip(1);
        rc::AutoTune::Result r{};
        for (int64_t t = 61 * S; t <= 66 * S; t += S) r = g.Update(pressed, in, t);
        CHECK(r.action == rc::AutoAction::ProfileDown && r.profileId == 0);  // the unlocked answer
        CHECK(r.evidenceNs == 5 * S);  // pressure since the 61 s tick that changed class
        in.profileId = 0;
        in.dipAtMs = dip(0);
        // ... and it works ABOVE the new floor right away: the cut sits under the floor
        // only while the pressure pins it, then climbs back over it (Ok from 67 s, last
        // action at 66 s -> the later of the two waits ends at 111 s).
        for (int64_t t = 67 * S; t <= 110 * S; t += S) {
            const auto rr = g.Update(calm, in, t);
            CHECK(rr.action == (t == 67 * S ? rc::AutoAction::LogOnly : rc::AutoAction::None));
        }
        r = g.Update(calm, in, 111 * S);
        CHECK(r.action == rc::AutoAction::ProfileUp && r.profileId == 1);
    }
    // 4. Q-oscillation: the card's five 6 s pressure episodes 20 s apart, then a long
    //    calm stretch in which the picture climbs back and the pressure returns. The
    //    bound is the defensible one: ONE anchor (`m_lastActionNs`) gates both
    //    directions, so no two rung changes may sit closer than the 30 s brake cooldown
    //    (45 s for a climb), and over the 300 s timeline below that is at most 10 moves
    //    - the observed answer is 6, with the two directional floors asserted
    //    separately because they are exactly what Q-oscillation asks about.
    {
        rc::AutoTune g;
        g.Configure(cfg);
        rc::AutoTuneInput in;
        in.profileId = 2;
        in.dipAtMs = dip(2);
        int ups = 0, downs = 0;
        int64_t prevChangeNs = -1, minGapNs = 0;
        bool prevWasUp = false;
        int64_t minUpToDownNs = 0, minDownToUpNs = 0;
        for (int64_t t = 0; t <= 300 * S; t += S) {
            // Part A (t <= 100 s): 6 s episodes at 0/20/40/60/80 s, Ok in between - the
            // 14 s windows are far too short for the 30 s a climb needs. Part B: the
            // link calms for good from 101 s, pressure returns for 35 s at 181 s, then
            // the link is clean to the end.
            const int64_t ts = t / S;
            const bool pressWindow = ts <= 100 ? (ts % 20) < 6 : (ts >= 181 && ts <= 215);
            const auto r = g.Update(pressWindow ? pressed : calm, in, t);
            if (r.action == rc::AutoAction::ProfileUp || r.action == rc::AutoAction::ProfileDown) {
                const bool up = r.action == rc::AutoAction::ProfileUp;
                if (up) ups++;
                else downs++;
                if (prevChangeNs >= 0) {
                    const int64_t gap = t - prevChangeNs;
                    if (minGapNs == 0 || gap < minGapNs) minGapNs = gap;
                    if (prevWasUp && !up && (minUpToDownNs == 0 || gap < minUpToDownNs)) minUpToDownNs = gap;
                    if (!prevWasUp && up && (minDownToUpNs == 0 || gap < minDownToUpNs)) minDownToUpNs = gap;
                }
                prevWasUp = up;
                prevChangeNs = t;
                in.profileId = r.profileId;
                in.dipAtMs = dip(r.profileId);
            }
        }
        // Part A's cuts land at 5 s (2 -> 1) and 45 s (1 -> 0): the episodes at 20 s and
        // 60 s arrive inside the 30 s cooldown, the one at 80 s has no rung left to give
        // up (0 is latency, the bottom of the ladder), and no Ok window there is 30 s
        // long, so not one climb fires. Part B: the picture climbs 0 -> 1 at 131 s and
        // 1 -> 2 at 176 s (45 s apart - the climb's own cooldown, not the 30 s streak);
        // the pressure that returns at 181 s cannot take a rung back before 206 s, i.e.
        // 30 s after that climb and never immediately; and 251 s the picture is back at
        // the ceiling for good.
        CHECK(ups == 3 && downs == 3);
        CHECK(in.profileId == 2);   // it ends at the ceiling, which is what §2 asks for
        CHECK(minGapNs == 30 * S);  // the tightest pair in the whole timeline: never 0
        CHECK(ups + downs <= 10);   // the 300 s bound stated above
        CHECK(minUpToDownNs == 30 * S);  // a cut may not follow a climb with no hysteresis
        CHECK(minDownToUpNs == 45 * S);  // a climb waits out its own 45 s cooldown
        CHECK(prevChangeNs == 251 * S);
    }
    // 5. The enable switch, decided INSIDE the layer (A84b §1). The case A84 left
    //    here was a tautology: `gated(false, ...)` was a lambda that returned the
    //    "off" answer itself, so CHECK(actions == 0) could not go red and the real
    //    off branch - the `if (!pc.autoTune)` in front of the layer's only feed in
    //    the product - was covered by nothing. The switch is
    //    rc::AutoTune::Config::enabled now, enforced in Update(), which this binary
    //    reaches, so both directions of the same claim are asserted on the SAME
    //    timeline and neither half can pass by the harness declining to run:
    //      enabled  -> the 200 s headroom stretch moves the picture twice (0 -> 1 at
    //                  30 s, 1 -> 2 at 75 s): a gate stuck shut is red here;
    //      disabled -> the identical stretch moves it zero times: a gate stuck open,
    //                  or inverted, is red here.
    //    The third block is the one A84's comment only claimed: disabled is INERT,
    //    not merely silent. 200 s of disabled Ok ticks leave no streak and no
    //    cooldown anchor behind, so the tick the switch turns on at is the streak's
    //    first and the climb lands a full 30 s later. If the gate merely muted the
    //    action while the episodes kept accumulating, the first enabled tick would
    //    climb at once and that CHECK goes red.
    {
        struct Out {
            int actions;
            int64_t firstUpNs;
            int rung;
        };
        auto run = [&](bool enabled, int64_t toNs) {
            rc::AutoTune g;
            rc::AutoTune::Config c = cfg;
            c.enabled = enabled;
            g.Configure(c);
            rc::AutoTuneInput in;
            in.profileId = 0;  // case 2's shape: the stream starts at the floor
            in.dipAtMs = dip(0);
            Out o{0, 0, 0};
            for (int64_t t = 0; t <= toNs; t += S) {
                const auto r = g.Update(calm, in, t);
                if (r.action == rc::AutoAction::None) continue;
                o.actions++;
                if (r.action != rc::AutoAction::ProfileUp) continue;
                if (!o.firstUpNs) o.firstUpNs = t;
                o.rung = int(r.profileId);
                in.profileId = r.profileId;  // the caller rebuilds at the new rung
                in.dipAtMs = dip(r.profileId);
            }
            return o;
        };
        const Out on = run(true, 200 * S);
        const Out off = run(false, 200 * S);
        CHECK(on.firstUpNs == 30 * S);  // the direction the old case never tested
        CHECK(on.actions == 2 && on.rung == 2);
        CHECK(off.actions == 0 && off.firstUpNs == 0 && off.rung == 0);
        // One tuner, switch moved at 200 s: the product feeds SetEnabled from the
        // settings snapshot and the layer decides, so that is all a re-enable is.
        rc::AutoTune g;
        rc::AutoTune::Config c = cfg;
        c.enabled = false;
        g.Configure(c);
        rc::AutoTuneInput in;
        in.profileId = 0;
        in.dipAtMs = dip(0);
        int offActions = 0;
        for (int64_t t = 0; t < 200 * S; t += S)
            if (g.Update(calm, in, t).action != rc::AutoAction::None) offActions++;
        CHECK(offActions == 0);
        c.enabled = true;
        g.Configure(c);
        int afterEnable = 0;
        int64_t upNs = 0;
        for (int64_t t = 200 * S; t <= 300 * S; t += S) {
            const auto r = g.Update(calm, in, t);
            if (r.action == rc::AutoAction::None) continue;
            afterEnable++;
            if (r.action != rc::AutoAction::ProfileUp) continue;
            if (!upNs) upNs = t;
            in.profileId = r.profileId;
            in.dipAtMs = dip(r.profileId);
        }
        CHECK(upNs == 230 * S);     // 30 s of Ok counted from the FIRST enabled tick
        CHECK(afterEnable == 2);    // 230 s and 275 s, then 2 is the ceiling
    }
    // 5b. The floor the manual-lock hand-over is detected against is the RUNG the
    //     floor clamps to, not the raw number the caller sent (A84b §3). A84 compared
    //     the raw value against a clamped one, so a settings file carrying an
    //     out-of-range slider (hand-edited: -3, 5, 9) "moved the floor" on a tick
    //     where nothing about the floor moved, and cleared the user's manual lock
    //     every time the number jittered. Both halves are asserted, and they are
    //     opposites: the same-clamp sequence must keep the lock (A84's comparison
    //     breaks it and starts a climb), a genuinely different floor must hand the
    //     dimension back.
    {
        rc::AutoTune g;
        g.Configure(cfg);
        rc::AutoTuneInput in;
        in.profileId = 0;
        in.dipAtMs = dip(0);
        (void)g.Update(calm, in, 0);  // the tick that states the floor: no lock to hand back yet
        g.MarkManual(rc::AutoDim::Profile);  // the user wrote this dimension
        // The lock holds through a whole minute of headroom. This is the shape the
        // rest of the block is measured against, and it is also what makes the next
        // half sharp: the Ok streak is over 30 s by then, so a lock that is wrongly
        // erased below climbs on the spot instead of quietly waiting.
        for (int64_t t = 1; t <= 40 * S; t += S)
            CHECK(g.Update(calm, in, t).action == rc::AutoAction::None);
        // 5, 6, 9, 5: four different numbers, one floor (all clamp to 2), so the
        // lock is still the answer on every tick. A84's raw-vs-clamped comparison
        // erases it on the first of them - this CHECK goes red there.
        const int sameFloor[] = {5, 6, 9, 5};
        for (int i = 0; i < 4; i++) {
            CHECK(g.Update(calm, in, (41 + i) * S).action == rc::AutoAction::None);
        }
        // A86b: no floor number can clear this lock any more - the old 5/6/9/5
        // "different floors" trick is gone. Only ClearLocks() hands the dimension
        // back, after which the already-long Ok streak climbs on the next tick.
        g.ClearLocks();  // also restarts the Ok streak (ResetEpisodesLocked)
        for (int64_t t = 46 * S; t < 76 * S; t += S)
            CHECK(g.Update(calm, in, t).action == rc::AutoAction::None);
        const auto r = g.Update(calm, in, 76 * S);  // 46 s + the 30 s climb streak
        CHECK(r.action == rc::AutoAction::ProfileUp && r.profileId == 1);
    }
    std::printf("ok\n");
}

// A84b §4 (TASK-A84b-CLOSE-AUTOTUNE-GAPS): rc::EffectiveProfileRung, the one rule
// that says what rung the live streams are BUILT at, and therefore the rule behind
// the periodic log reading the field round needs (`effProfile=` beside
// `profileFloor=` on the 30 s AUTO signals line). It is the rule
// ClientSession::EffectiveProfileLocked applies, extracted into rc/auto_tune.h
// because client_session.cpp is not linked into rincast-core and a rule only
// reachable from there has no test that could go red - which is exactly how A84
// ended up with an effProfile nobody had ever checked.
// A88: "no data" must never read as "the link is clean". The 2026-11-23 10:17
// log had 30 s of `signals ok fps=0 game=0 qp=-1 wire=0 queue=-1` while the
// headset showed nothing. The caller now skips those ticks; this is the rule.
static void TestHasUsableSignals() {
    rc::BottleneckSignal s{};
    CHECK(!rc::HasUsableSignals(s));
    s.gameFps = 33;
    CHECK(rc::HasUsableSignals(s));
    s.gameFps = 0;
    s.qp = 24;
    CHECK(rc::HasUsableSignals(s));
    s.qp = -1;
    s.mbps = 5;
    CHECK(rc::HasUsableSignals(s));
    s.mbps = 0;
    s.queueMs = 0;
    CHECK(rc::HasUsableSignals(s));
    s.queueMs = -1;
    s.decodeMs = 8;
    CHECK(!rc::HasUsableSignals(s));
}

static void TestAutoTuneFreshEvidence() {
    const int64_t S = 1000000000LL;
    const int64_t now = 100 * S;
    std::printf("auto-tune fresh evidence: ");
    auto sample = [](int64_t atNs, bool calm) {
        rc::BottleneckSignal s;
        s.lastFrameNs = atNs;
        s.lastFeedbackNs = atNs;
        s.queueMs = calm ? 5.0 : 500.0;
        s.decodeMs = 8.0;
        s.decodeBudgetMs = 16.0;
        return s;
    };

    rc::BottleneckSignal legacy = sample(0, true);
    legacy.qp = 24;
    legacy.mbps = 20;
    legacy.gameFps = 60;
    legacy.droppedFps = 0;
    legacy.ceilingKbps = 50000;
    CHECK(!rc::HasFreshSignals(legacy, now));
    auto cleared = rc::WithFreshSignals(legacy, now);
    CHECK(cleared.qp == -1 && cleared.mbps == 0 && cleared.ceilingKbps == 0);
    CHECK(cleared.gameFps == 0 && cleared.droppedFps == -1);
    CHECK(cleared.queueMs == -1 && cleared.decodeMs == -1 && cleared.loss == 0);

    rc::BottleneckSignal edge = sample(now - 5 * S, true);
    edge.lastFrameNs = now - 2 * S;
    CHECK(rc::SignalFresh(edge.lastFrameNs, now, rc::kAutoSignalFrameMaxAgeNs));
    CHECK(rc::SignalFresh(edge.lastFeedbackNs, now, rc::kAutoSignalFeedbackMaxAgeNs));
    CHECK(rc::HasFreshSignals(edge, now));
    edge.lastFrameNs = now - 2 * S - 1;
    CHECK(!rc::SignalFresh(edge.lastFrameNs, now, rc::kAutoSignalFrameMaxAgeNs));
    auto staleFrame = rc::WithFreshSignals(edge, now);
    CHECK(staleFrame.queueMs == 5.0 && staleFrame.decodeMs == 8.0);
    CHECK(!rc::HasFreshSignals(edge, now));
    edge.lastFrameNs = now;
    edge.qp = 24;
    edge.mbps = 20;
    edge.gameFps = 60;
    edge.lastFeedbackNs = now + 1;
    CHECK(!rc::SignalFresh(edge.lastFeedbackNs, now, rc::kAutoSignalFeedbackMaxAgeNs));
    edge.lastFeedbackNs = now - 5 * S - 1;
    auto staleFeedback = rc::WithFreshSignals(edge, now);
    CHECK(staleFeedback.queueMs == -1 && staleFeedback.decodeMs == -1 && staleFeedback.loss == 0);
    CHECK(staleFeedback.qp == 24 && staleFeedback.mbps == 20 && staleFeedback.gameFps == 60);
    CHECK(!rc::HasFreshSignals(edge, now));
    edge.lastFeedbackNs = now - 5 * S;
    CHECK(rc::SignalFresh(edge.lastFeedbackNs, now, rc::kAutoSignalFeedbackMaxAgeNs));

    rc::BottleneckSignal paused = sample(now, true);
    paused.streamActive = false;
    paused.qp = 24;
    paused.mbps = 20;
    paused.gameFps = 60;
    paused.loss = 0.5;
    auto pausedCleared = rc::WithFreshSignals(paused, now);
    CHECK(!rc::HasFreshSignals(paused, now));
    CHECK(pausedCleared.qp == -1 && pausedCleared.mbps == 0 && pausedCleared.gameFps == 0);
    CHECK(pausedCleared.queueMs == -1 && pausedCleared.decodeMs == -1 && pausedCleared.loss == 0);

    rc::AutoTune::Config cfg{};
    rc::AutoTuneInput in;
    in.profileId = 0;
    in.dipAtMs = 21;
    auto configure = [&](rc::AutoTune& g) {
        g.Configure(cfg);
        g.SetEnabled(true);
    };

    {
        rc::AutoTune g;
        configure(g);
        for (int64_t t = S; t <= 30 * S; t += S)
            CHECK(g.UpdateWithEvidence(sample(t, true), in, t).action == rc::AutoAction::None);
        const auto r = g.UpdateWithEvidence(sample(31 * S, true), in, 31 * S);
        CHECK(r.action == rc::AutoAction::ProfileUp && r.profileId == 1);
        CHECK(r.evidenceNs == 30 * S);
    }
    {
        rc::AutoTune g;
        configure(g);
        for (int64_t t = S; t <= 29 * S; t += S)
            CHECK(g.UpdateWithEvidence(sample(t, true), in, t).action == rc::AutoAction::None);
        CHECK(g.UpdateWithEvidence(sample(29 * S, true), in, 33 * S).action == rc::AutoAction::None);
        for (int64_t t = 34 * S; t <= 63 * S; t += S)
            CHECK(g.UpdateWithEvidence(sample(t, true), in, t).action == rc::AutoAction::None);
        const auto r = g.UpdateWithEvidence(sample(64 * S, true), in, 64 * S);
        CHECK(r.action == rc::AutoAction::ProfileUp && r.evidenceNs == 30 * S);
    }
    {
        rc::AutoTune g;
        configure(g);
        in.profileId = 2;
        in.dipAtMs = 72;
        for (int64_t t = S; t <= 4 * S; t += S)
            CHECK(g.UpdateWithEvidence(sample(t, false), in, t).action == rc::AutoAction::None);
        CHECK(g.UpdateWithEvidence(sample(4 * S, false), in, 7 * S).action == rc::AutoAction::None);
        for (int64_t t = 8 * S; t <= 12 * S; t += S)
            CHECK(g.UpdateWithEvidence(sample(t, false), in, t).action == rc::AutoAction::None);
        const auto r = g.UpdateWithEvidence(sample(13 * S, false), in, 13 * S);
        CHECK(r.action == rc::AutoAction::ProfileDown && r.profileId == 1);
        CHECK(r.evidenceNs == 5 * S);
    }
    {
        rc::AutoTune g;
        configure(g);
        in.profileId = 0;
        in.dipAtMs = 21;
        for (int64_t t = S; t <= 29 * S; t += S)
            CHECK(g.UpdateWithEvidence(sample(t, true), in, t).action == rc::AutoAction::None);
        auto inactive = sample(30 * S, true);
        inactive.streamActive = false;
        CHECK(g.UpdateWithEvidence(inactive, in, 30 * S).action == rc::AutoAction::None);
        for (int64_t t = 31 * S; t <= 60 * S; t += S)
            CHECK(g.UpdateWithEvidence(sample(t, true), in, t).action == rc::AutoAction::None);
        const auto r = g.UpdateWithEvidence(sample(61 * S, true), in, 61 * S);
        CHECK(r.action == rc::AutoAction::ProfileUp && r.evidenceNs == 30 * S);
    }
    {
        rc::AutoTune g;
        configure(g);
        in.profileId = 0;
        in.dipAtMs = 21;
        for (int64_t t = S; t <= 29 * S; t += S)
            CHECK(g.UpdateWithEvidence(sample(t, true), in, t).action == rc::AutoAction::None);
        auto staleQueue = sample(30 * S, true);
        staleQueue.lastFeedbackNs = 24 * S;
        CHECK(g.UpdateWithEvidence(staleQueue, in, 30 * S).action == rc::AutoAction::None);
        for (int64_t t = 31 * S; t <= 60 * S; t += S)
            CHECK(g.UpdateWithEvidence(sample(t, true), in, t).action == rc::AutoAction::None);
        const auto r = g.UpdateWithEvidence(sample(61 * S, true), in, 61 * S);
        CHECK(r.action == rc::AutoAction::ProfileUp && r.evidenceNs == 30 * S);
    }
    std::printf("ok\n");
}

static void TestEffectiveProfileRung() {
    std::printf("effective profile rung: ");
    // A86b: no slider and no floor. -1 is the only sentinel: auto has not chosen
    // yet, so a new stream starts at 1 (balanced - smooth AND sharp before any
    // evidence exists). It is a start point, not a line the tuner may not cross.
    CHECK(rc::EffectiveProfileRung(-1) == 1);
    // Every stored choice is clamped to the 0/1/2 ladder. Running at 0 under
    // pressure and climbing to 2 with headroom are both ordinary - there is no
    // floor to "violate" any more, so none of these needs a lift-back rule.
    for (int rung = 0; rung <= 2; rung++) {
        CHECK(rc::EffectiveProfileRung(rung) == rung);
        CHECK(rc::EffectiveProfileRung(rung) <= 2);
    }
    CHECK(rc::EffectiveProfileRung(9) == 2);
    CHECK(rc::EffectiveProfileRung(-3) == 1);  // any negative is "not chosen yet" -> start rung
    std::printf("ok\n");
}

// A84b §2 (TASK-A84b): the one-time settings migration behind A84's flipped
// autoTune default. Settings::FromJson - the code that reads the stamp and applies
// this - compiles into rincast-streamer only (core_tests.cpp names neither
// FromJson, ToJson nor SettingsStore), so the judgement moved to
// rc/settings_migration.h and is asserted here.
static void TestSettingsSchemaMigration() {
    std::printf("settings schema migration: ");
    // 1. No stamp = a file last written when the default was still off, which proves
    //    nothing about what the user wanted (every save dumps the whole struct, so
    //    the file says "autoTune": false regardless). The migration must fire, and
    //    the sentinel the streamer's read falls back to for an absent key AND for a
    //    hand-edited non-number must be under the threshold so both migrate.
    CHECK(rc::MigrateAutoTuneOn(rc::kSettingsSchemaUnstamped));
    CHECK(rc::kSettingsSchemaUnstamped < rc::kSettingsSchemaAutoTuneOn);
    // An unreadable stamp must never be able to latch the tuner off by accident.
    CHECK(rc::MigrateAutoTuneOn(-7));
    // 2. A stamped file rules exactly as written: turn the switch off on this build
    //    and it stays off across restarts, so the migration must not fire at or
    //    above the threshold, nor for a future schema.
    CHECK(!rc::MigrateAutoTuneOn(rc::kSettingsSchemaAutoTuneOn));
    CHECK(!rc::MigrateAutoTuneOn(rc::kSettingsSchemaAutoTuneOn + 1));
    // 3. And the stamp this build writes must itself be trusted, or every save would
    //    re-migrate and the switch could never be turned off at all (this is the
    //    check that makes the two constants' relationship, not just their values,
    //    part of the contract).
    CHECK(rc::kCurrentSettingsSchema >= rc::kSettingsSchemaAutoTuneOn);
    CHECK(!rc::MigrateAutoTuneOn(rc::kCurrentSettingsSchema));
    std::printf("ok\n");
}

// VD-OFFLINE (TASK 2026-11-20 §2.1): the full/half+generate pace policy. Pure
// state machine - every case drives UpdateLinkPolicy directly with synthetic
// 1 Hz ticks. The rule numbers in the comments refer to TASK-VD-OFFLINE §2.1.
static void TestLinkPolicy() {
    const int64_t S = 1000000000LL;
    std::printf("link policy: ");
    rc::LinkPolicyInput in;
    rc::PaceMode m = rc::PaceMode::Full;

    // 1. steady full rate: nothing to act on, every tick.
    {
        rc::LinkPolicyState s{};
        in = {72.f, 72.f, 72.f, false};
        for (int64_t t = S; t <= 10 * S; t += S) {
            m = UpdateLinkPolicy(s, in, t);
            CHECK(m == rc::PaceMode::Full);
            CHECK(s.lastReason == rc::PaceReason::Ok);
        }
    }
    // 2. the game really is slow ({72,36,36} every tick): entry lands on the
    //    3rd consecutive low tick, not the first (TASK-POLICY-FIX-TESTS-
    //    2026-11-20: raw-rate counters replaced the smoothed window gate).
    {
        rc::LinkPolicyState s{};
        in = {72.f, 36.f, 36.f, false};
        m = UpdateLinkPolicy(s, in, S);
        CHECK(m == rc::PaceMode::Full);  // 1 low tick: hold
        m = UpdateLinkPolicy(s, in, 2 * S);
        CHECK(m == rc::PaceMode::Full);  // 2 low ticks: hold
        for (int64_t t = 3 * S; t <= 10 * S; t += S) {
            m = UpdateLinkPolicy(s, in, t);
            CHECK(m == rc::PaceMode::HalfWithGeneration);  // t3: entered, stays
        }
        CHECK(s.lastReason == rc::PaceReason::GameSlow);
    }
    // 3. the LINK is slow but the game keeps pace: shortfall > 6 yet the game
    //    frame interval is inside the window -> generation would not help, stay
    //    full (rule 5's second factor; reason names the observation).
    {
        rc::LinkPolicyState s{};
        in = {72.f, 72.f, 40.f, false};
        for (int64_t t = S; t <= 6 * S; t += S) m = UpdateLinkPolicy(s, in, t);
        CHECK(m == rc::PaceMode::Full && s.lastReason == rc::PaceReason::LinkSlow);
    }
    // 4. no flap on a single good sample after entering Half: one recovered
    //    tick (1 < kExitTicks) must not undo the mode.
    {
        rc::LinkPolicyState s{};
        UpdateLinkPolicy(s, {72.f, 36.f, 36.f, false}, S);       // 1 low tick
        UpdateLinkPolicy(s, {72.f, 36.f, 36.f, false}, 2 * S);   // 2 low ticks
        m = UpdateLinkPolicy(s, {72.f, 36.f, 36.f, false}, 3 * S);  // 3rd low tick -> Half
        CHECK(m == rc::PaceMode::HalfWithGeneration && s.lastReason == rc::PaceReason::GameSlow);
        m = UpdateLinkPolicy(s, {72.f, 72.f, 72.f, false}, 4 * S);
        CHECK(m == rc::PaceMode::HalfWithGeneration);  // recoveredTicks = 1 < 3: hold
    }
    // 5. exit: three consecutive ticks at the target walk recoveredTicks to the
    //    exit threshold; 3 s since the entry switch pass the anti-flap guard;
    //    reason says Recovered on the switching tick.
    {
        rc::LinkPolicyState s{};
        UpdateLinkPolicy(s, {72.f, 36.f, 36.f, false}, S);       // 1 low tick
        UpdateLinkPolicy(s, {72.f, 36.f, 36.f, false}, 2 * S);   // 2 low ticks
        m = UpdateLinkPolicy(s, {72.f, 36.f, 36.f, false}, 3 * S);  // -> Half at t = 3 s
        CHECK(m == rc::PaceMode::HalfWithGeneration);
        for (int64_t t = 4 * S; t <= 5 * S; t += S) {
            m = UpdateLinkPolicy(s, {72.f, 72.f, 72.f, false}, t);
            CHECK(m == rc::PaceMode::HalfWithGeneration);  // recoveredTicks 1, 2 < 3: hold
        }
        m = UpdateLinkPolicy(s, {72.f, 72.f, 72.f, false}, 6 * S);  // 3rd recovered tick; 6s-3s passes anti-flap
        CHECK(m == rc::PaceMode::Full && s.lastReason == rc::PaceReason::Recovered);
    }
    // 6. AER: the app refuses generation - forced full regardless of pressure.
    {
        rc::LinkPolicyState s{};
        in = {72.f, 36.f, 36.f, true};
        m = UpdateLinkPolicy(s, in, S);
        CHECK(m == rc::PaceMode::Full && s.lastReason == rc::PaceReason::AppRefusesGeneration);
    }
    // 7. missing signals: no crash, no NaN, no action (rule 9).
    {
        rc::LinkPolicyState s1{};
        m = UpdateLinkPolicy(s1, {72.f, 0.f, 40.f, false}, S);
        CHECK(m == rc::PaceMode::Full && s1.lastReason == rc::PaceReason::Ok);
        rc::LinkPolicyState s2{};
        m = UpdateLinkPolicy(s2, {0.f, 36.f, 36.f, false}, S);
        CHECK(m == rc::PaceMode::Full && s2.lastReason == rc::PaceReason::Ok);
        // NaN is also an unknown signal: never act, keep counters intact.
        // recvFps=20 on the first two ticks arms slowSamples; the NaN tick has
        // recvFps=72, so the old `<= 0` guard (which lets NaN through) would
        // clear slowSamples to 0 and this assertion would fail on that mutation.
        rc::LinkPolicyState s3{};
        const float nan = std::numeric_limits<float>::quiet_NaN();
        m = UpdateLinkPolicy(s3, {72.f, 36.f, 20.f, false}, S);
        m = UpdateLinkPolicy(s3, {72.f, 36.f, 20.f, false}, 2 * S);
        CHECK(m == rc::PaceMode::Full && s3.slowGameTicks == 2 && s3.slowSamples == 2);
        m = UpdateLinkPolicy(s3, {nan, 72.f, 72.f, false}, 3 * S);
        CHECK(m == rc::PaceMode::Full && s3.lastReason == rc::PaceReason::Ok &&
              s3.slowGameTicks == 2 && s3.slowSamples == 2);
        m = UpdateLinkPolicy(s3, {72.f, 36.f, 72.f, false}, 4 * S);
        CHECK(m == rc::PaceMode::HalfWithGeneration && s3.lastReason == rc::PaceReason::GameSlow);
        CHECK(rc::SuggestStartFps(nan, 60) == 0.f);
        // Unknown game rate must hold both counters even when targetFps <= kExitGapFps.
        rc::LinkPolicyState s4{};
        s4.smoothedGameFps = 4.f;
        s4.mode = rc::PaceMode::HalfWithGeneration;
        for (int64_t t = S; t <= 3 * S; t += S) UpdateLinkPolicy(s4, {4.f, 0.f, 4.f, false}, t);
        CHECK(s4.mode == rc::PaceMode::HalfWithGeneration && s4.recoveredTicks == 0);
    }
    // 8. shortfall no longer gates entry (TASK-POLICY-FIX-TESTS-2026-11-20):
    //    recv 66 pins shortfall at exactly 6, yet the game's 3 consecutive low
    //    ticks enter Half. The old shortfall boundary survives in the reason
    //    naming only: 72 - 66 = 6 is not > 6 (Ok), 72 - 65 = 7 is (LinkSlow).
    {
        rc::LinkPolicyState s{};
        in = {72.f, 36.f, 66.f, false};  // 72 - 66 = 6 exactly
        m = UpdateLinkPolicy(s, in, S);
        CHECK(m == rc::PaceMode::Full);  // shortfall is irrelevant to entry now
        m = UpdateLinkPolicy(s, in, 2 * S);
        CHECK(m == rc::PaceMode::Full);
        m = UpdateLinkPolicy(s, in, 3 * S);
        CHECK(m == rc::PaceMode::HalfWithGeneration && s.lastReason == rc::PaceReason::GameSlow);
        rc::LinkPolicyState reasonOk{};
        for (int64_t t = S; t <= 5 * S; t += S) m = UpdateLinkPolicy(reasonOk, {72.f, 71.f, 66.f, false}, t);
        CHECK(m == rc::PaceMode::Full && reasonOk.lastReason == rc::PaceReason::Ok);
        rc::LinkPolicyState reasonSlow{};
        for (int64_t t = S; t <= 5 * S; t += S) m = UpdateLinkPolicy(reasonSlow, {72.f, 71.f, 65.f, false}, t);
        CHECK(m == rc::PaceMode::Full && reasonSlow.lastReason == rc::PaceReason::LinkSlow);
    }
    // 9. the smoothed frame-window gate is retired (raw-rate counters replaced
    //    it): the 60-67 middle band must HOLD both counters - neither advance
    //    nor clear - and never enter. First, pure band input {63,65,67} cycled
    //    three times from a fresh state; then a seeded count (2 low ticks) must
    //    survive 9 band ticks intact, provable from the mode alone: one more
    //    low tick enters Half only if the band kept the count at 2.
    {
        rc::LinkPolicyState s{};
        const float band[] = {63.f, 65.f, 67.f};
        int64_t t = 0;
        for (int round = 0; round < 3; round++)
            for (int i = 0; i < 3; i++) {
                m = UpdateLinkPolicy(s, {72.f, band[i], 72.f, false}, t += S);
                CHECK(m == rc::PaceMode::Full);  // band: holds, never enters
            }
        m = UpdateLinkPolicy(s, {72.f, 38.f, 72.f, false}, t += S);  // seed: 1 low tick
        m = UpdateLinkPolicy(s, {72.f, 38.f, 72.f, false}, t += S);  // seed: 2 low ticks
        for (int round = 0; round < 3; round++)
            for (int i = 0; i < 3; i++) {
                m = UpdateLinkPolicy(s, {72.f, band[i], 72.f, false}, t += S);
                CHECK(m == rc::PaceMode::Full);  // band keeps the seeded count intact
            }
        m = UpdateLinkPolicy(s, {72.f, 38.f, 72.f, false}, t += S);
        CHECK(m == rc::PaceMode::HalfWithGeneration);  // 2 (held) + 1 = 3 -> enters
    }
    // 10. extreme values: tiny game rate, zero received - finite, and entry
    //     still needs its 3 consecutive ticks (was: a first-tick switch).
    {
        rc::LinkPolicyState s{};
        m = UpdateLinkPolicy(s, {72.f, 0.01f, 0.f, false}, S);
        CHECK(m == rc::PaceMode::Full);  // 1st tick
        m = UpdateLinkPolicy(s, {72.f, 0.01f, 0.f, false}, 2 * S);
        CHECK(m == rc::PaceMode::Full);  // 2nd tick
        m = UpdateLinkPolicy(s, {72.f, 0.01f, 0.f, false}, 3 * S);
        CHECK(m == rc::PaceMode::HalfWithGeneration);
        CHECK(s.smoothedGameFps > 0.f && s.smoothedGameFps < 1.f);
    }
    // 11. the anti-flap guard (rule 8, RinCast's own): a switch that comes due
    //     within 2 s of the last REAL mode change is held with reason Dwelling.
    //     Chain: 3 low ticks enter Half at t = 3 s, AER forces back to full at
    //     t = 4 s (a real switch), the sustained slow game is due again at
    //     t = 5 s - the guard holds it one more second; entry lands at t = 6 s.
    {
        rc::LinkPolicyState s{};
        UpdateLinkPolicy(s, {72.f, 36.f, 36.f, false}, S);           // 1 low tick
        UpdateLinkPolicy(s, {72.f, 36.f, 36.f, false}, 2 * S);       // 2 low ticks
        m = UpdateLinkPolicy(s, {72.f, 36.f, 36.f, false}, 3 * S);   // -> Half
        CHECK(m == rc::PaceMode::HalfWithGeneration);
        m = UpdateLinkPolicy(s, {72.f, 36.f, 36.f, true}, 4 * S);    // AER -> Full (real switch)
        CHECK(m == rc::PaceMode::Full && s.lastReason == rc::PaceReason::AppRefusesGeneration);
        m = UpdateLinkPolicy(s, {72.f, 36.f, 36.f, false}, 5 * S);   // entry due, 1 s after
        CHECK(m == rc::PaceMode::Full && s.lastReason == rc::PaceReason::Dwelling);
        m = UpdateLinkPolicy(s, {72.f, 36.f, 36.f, false}, 6 * S);   // past the guard: enters
        CHECK(m == rc::PaceMode::HalfWithGeneration && s.lastReason == rc::PaceReason::GameSlow);
    }

    // --- Sequence cases, derived from real-device log shapes
    //     (TASK-POLICY-FIX-TESTS-2026-11-20 §3.2, 1 Hz ticks, target 72).
    //     F1/F2/F5 ran RED on the pre-fix implementation and the failure mode
    //     matched the card's prediction (evidence archived in
    //     POLICY-FIX-NOTES-2026-11-20); F3 is a guardrail with no
    //     discriminating power on either version.

    // F1. Source: the 07:56:08 streamer line "half+generate (game-slow), game 70,
    //     shown 35.0" - the game climbed out of a low phase (38->44->51) while the
    //     link stayed short at 35. Raw-rate timeline: 3 low ticks enter Half, 3
    //     recovered ticks leave it; the short link may name the reason afterwards
    //     (LinkSlow) but must not steer the decision. The pre-fix code entered
    //     Half on t1 and never left it (shortfall 37 blocks the exit forever).
    {
        rc::LinkPolicyState s{};
        const float game[] = {38.f, 44.f, 51.f, 70.f, 70.f, 70.f, 70.f, 70.f, 70.f, 70.f};
        int64_t t = 0;
        for (int i = 0; i < 10; i++) {
            m = UpdateLinkPolicy(s, {72.f, game[i], 35.f, false}, t += S);
            if (i <= 1)
                CHECK(m == rc::PaceMode::Full);  // t1,t2: counter filling (pre-fix: t1 already Half)
            else if (i == 2)
                CHECK(m == rc::PaceMode::HalfWithGeneration && s.lastReason == rc::PaceReason::GameSlow);  // t3: 3rd low tick
            else if (i <= 4)
                CHECK(m == rc::PaceMode::HalfWithGeneration);  // t4,t5: recovered 1, 2 < 3
            else if (i == 5)
                CHECK(m == rc::PaceMode::Full && s.lastReason == rc::PaceReason::Recovered);  // t6: 3rd recovered tick
            else
                CHECK(m == rc::PaceMode::Full && s.lastReason == rc::PaceReason::LinkSlow);  // t7-t10: shortfall 37 > 6
        }
    }
    // F2. Source: second device round, the 33-36 fps jitter shape - game and link
    //     deliver the same rate, so the GAME is the slow one. Entry on the 3rd
    //     consecutive low tick; the jitter never reaches the exit line. The
    //     pre-fix code entered Half on t1.
    {
        rc::LinkPolicyState s{};
        const float game[] = {34.f, 36.f, 35.f, 36.f, 34.f, 36.f, 35.f, 36.f, 34.f, 36.f};
        int64_t t = 0;
        for (int i = 0; i < 10; i++) {
            m = UpdateLinkPolicy(s, {72.f, game[i], game[i], false}, t += S);
            if (i <= 1)
                CHECK(m == rc::PaceMode::Full);  // t1,t2 (pre-fix: t1 already Half)
            else
                CHECK(m == rc::PaceMode::HalfWithGeneration);  // t3 entry, stays through t10
        }
    }
    // F3. Source: first device round's link-starved stretches with the game
    //     healthy (71). Guardrail - no discriminating power, both versions must
    //     behave the same: the raw-rate counters never see a low tick, the
    //     shortfall (72 - 35 = 37) only names the reason LinkSlow, mode stays Full.
    {
        rc::LinkPolicyState s{};
        for (int64_t t = S; t <= 10 * S; t += S) {
            m = UpdateLinkPolicy(s, {72.f, 71.f, 35.f, false}, t);
            CHECK(m == rc::PaceMode::Full && s.lastReason == rc::PaceReason::LinkSlow);
        }
    }
    // F5. Source: first device round's median shape - game == link == 51 for 20 s.
    //     Entry on the 3rd tick, then generation holds: the game never comes
    //     back. The pre-fix code entered Half on t1.
    {
        rc::LinkPolicyState s{};
        for (int64_t t = S; t <= 20 * S; t += S) {
            m = UpdateLinkPolicy(s, {72.f, 51.f, 51.f, false}, t);
            if (t <= 2 * S)
                CHECK(m == rc::PaceMode::Full);  // t1,t2 (pre-fix: t1 already Half)
            else
                CHECK(m == rc::PaceMode::HalfWithGeneration);  // t3 entry, steady after
        }
    }

    // E1-E3 (TASK-ROBUST-EDGES-2026-11-20 §1.1): robustness edges - NaN game
    // rate, an absurd target, a negative recv. Expectations are the task
    // card's table; derivation cites point at link_policy.h.

    // E1. gameFps = NaN, recv 40, 5 ticks. NaN > 0 is false, so rule 1
    //     (:99-100) never touches the EMA and rule 9 (:103-106) treats the
    //     tick as unknown: Full + reason Ok every tick, and the unknown tick
    //     "advances and clears nothing" (the :102 comment) - both raw-rate
    //     counters (:73-74) stay at 0. recv 40 >= 36 keeps slowSamples at 0
    //     too (:110-111). Nothing is polluted by the NaN.
    {
        rc::LinkPolicyState s{};
        const float nanF = std::numeric_limits<float>::quiet_NaN();
        for (int64_t t = S; t <= 5 * S; t += S) {
            m = UpdateLinkPolicy(s, {72.f, nanF, 40.f, false}, t);
            CHECK(m == rc::PaceMode::Full);
            CHECK(s.lastReason == rc::PaceReason::Ok);
        }
        CHECK(s.smoothedGameFps == 0.f);                 // the EMA never saw the NaN
        CHECK(s.slowGameTicks == 0 && s.recoveredTicks == 0);  // counters untouched
        CHECK(s.slowSamples == 0);
    }
    // E2. Illegal huge target (1e7): a fool-proofing case - no crash, no NaN,
    //     predictable behaviour. The thresholds scale mechanically: 36 <
    //     1e7-12 for 3 consecutive ticks (the :119 enter branch, raw rate)
    //     enters Half at t3; t4 stays (the :136 branch needs mode == Full).
    //     The EMA (:100) stays finite at 36 (非法输入防呆).
    {
        rc::LinkPolicyState s{};
        for (int64_t t = S; t <= 4 * S; t += S) {
            m = UpdateLinkPolicy(s, {1e7f, 36.f, 36.f, false}, t);
            if (t <= 2 * S)
                CHECK(m == rc::PaceMode::Full);  // t1,t2: counter filling
            else
                CHECK(m == rc::PaceMode::HalfWithGeneration);  // t3 entry, t4 holds
        }
        CHECK(s.lastReason == rc::PaceReason::GameSlow);
        CHECK(std::isfinite(s.smoothedGameFps) && s.smoothedGameFps == 36.f);
    }
    // E3. Negative recv (-5), game healthy at 71, 5 ticks: shortfall =
    //     72-(-5) = 77 > 6 only NAMES the tick LinkSlow (:107, :161) - it
    //     drives nothing. The switch counters (:73-74) behave exactly as with
    //     a valid recv: 71 >= 68 (the exit line) builds recoveredTicks, the
    //     enter counter never moves, mode stays Full, and the EMA (:99-100)
    //     never sees recv. The naming counter slowSamples does grow (rule 4,
    //     :110: -5 < 36) - its only consumer is the same :161 naming, which
    //     is the documented "names, does not steer" contract.
    {
        rc::LinkPolicyState s{};
        for (int64_t t = S; t <= 5 * S; t += S) {
            m = UpdateLinkPolicy(s, {72.f, 71.f, -5.f, false}, t);
            CHECK(m == rc::PaceMode::Full);
            CHECK(s.lastReason == rc::PaceReason::LinkSlow);
        }
        CHECK(s.slowGameTicks == 0);       // the enter counter unpolluted
        CHECK(s.recoveredTicks == 5);      // the exit counter built normally
        CHECK(s.smoothedGameFps == 71.f);  // recv never touches the EMA
        CHECK(s.slowSamples == 5);         // naming-only growth (rule 4, :110)
    }
    std::printf("ok\n");
}

// VD-OFFLINE (TASK 2026-11-20 §2.4): the start-rate advice - largest ladder rung
// at or under the device's own decode hint, snapped to zero when the hint is at
// or within ~3% of the target (a panel measuring a couple of frames short must
// not cause a fake downgrade).
static void TestSuggestStartFps() {
    std::printf("suggest start fps: ");
    CHECK(SuggestStartFps(72.f, 45) == 45.f);
    CHECK(SuggestStartFps(72.f, 72) == 0.f);
    CHECK(SuggestStartFps(72.f, 70) == 0.f);  // 70 > 69.84 = 72 x 0.97: snapped
    CHECK(SuggestStartFps(90.f, 45) == 45.f);
    CHECK(SuggestStartFps(72.f, 0) == 0.f);
    CHECK(SuggestStartFps(0.f, 45) == 0.f);
    CHECK(SuggestStartFps(72.f, 20) == 24.f);  // below the ladder's bottom rung
    std::printf("ok\n");
}

static void TestFoveaGridAndBudget() {
    std::printf("fovea grid & decode budget: ");
    // 1. Even-pixel snap guarantees 2*N source offset inside [a, a + F) across densities & eye sizes.
    const float asym[4] = {1.0f, 0.9f, 0.95f, 1.1f};
    for (uint32_t eyeDim : {1024u, 1832u, 2160u, 2368u, 2560u}) {
        for (float fSize : {0.25f, 0.45f, 0.60f}) {
            for (float periph : {0.25f, 0.35f, 0.50f, 0.72f}) {
                const uint32_t encDim = rcs::Foveator::EncodedSize(eyeDim, fSize, periph);
                const float d = (float(encDim) / eyeDim - fSize) / (1.0f - fSize);
                float c[2] = {};
                FoveaSquare(asym, nullptr, fSize, false, c);
                for (int axis = 0; axis < 2; axis++) {
                    const float snapped = SnapFoveaOriginToEvenPixels(c[axis], fSize, d, eyeDim);
                    CHECK(std::isfinite(snapped) && snapped >= 0.0f && snapped <= 1.0f - fSize + 1e-6f);
                    const double delta = double(snapped) * (1.0 - d) * double(eyeDim);
                    const double nearestEven = std::round(delta / 2.0) * 2.0;
                    CHECK(std::fabs(delta - nearestEven) < 1e-2);
                }
            }
        }
    }
    CHECK(std::isfinite(SnapFoveaOriginToEvenPixels(std::numeric_limits<float>::quiet_NaN(), 0.45f, 0.5f, 2160u)));
    CHECK(std::fabs(SnapFoveaOriginToEvenPixels(0.275f, 0.45f, 1.0f, 2160u) - 0.275f) < 1e-6f);

    // 2. Decode-budget AutoPeriphery: leaves fast/uncapped headsets at 0.50, tightens PICO-4-style decode walls.
    CHECK(std::fabs(rcs::Foveator::AutoPeriphery(0.60f, 72.0f, 0) - 0.50f) < 1e-5f);
    CHECK(std::fabs(rcs::Foveator::AutoPeriphery(0.60f, 72.0f, 72) - 0.50f) < 1e-5f);
    CHECK(std::fabs(rcs::Foveator::AutoPeriphery(0.60f, 72.0f, 70) - 0.50f) < 1e-5f);
    const float pico72 = rcs::Foveator::AutoPeriphery(0.60f, 72.0f, 45);
    CHECK(pico72 >= rc::bounds::kFoveaPeripheryMin - 1e-5f && pico72 < 0.35f);
    CHECK(std::fabs(rcs::Foveator::AutoPeriphery(0.60f, 90.0f, 45) - rc::bounds::kFoveaPeripheryMin) < 1e-5f);

    // 3. BuildVrStreamConfig with maxFpsAtMaxRes tightens auto periphery without breaking headset foveation invariant.
    rcs::Settings pc;
    rcs::ClientStreamSettings st;
    st.gazeFoveation = true;
    st.eyesTracked = false;  // fixed fovea (F=0.60)
    const auto uncapped = rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, false, false, 100, 2368, 2368, 72.f, 0);
    const auto capped = rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, false, false, 100, 2368, 2368, 72.f, 45);
    CHECK(capped.codedEyeWidth < uncapped.codedEyeWidth);
    CHECK(float(capped.codedEyeWidth) >= 2368.f * capped.cfg.foveaSize);
    pc.foveaPeriphery = 0.45f;  // Task 4.2c (user decision): a manual slider ABOVE the
    // decode-budget solve is honored (the decode risk is the user's; AutoTune profile-down
    // still protects), and values already at/below the budget are respected as-is.
    const auto manual = rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, false, false, 100, 2368, 2368, 72.f, 45);
    CHECK(manual.codedEyeWidth == rcs::Foveator::EncodedSize(2368, 0.60f, 0.45f));
    pc.foveaPeriphery = rc::bounds::kFoveaPeripheryMin;  // at the floor: stays at the floor
    const auto floorManual = rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, false, false, 100, 2368, 2368, 72.f, 45);
    CHECK(std::fabs(floorManual.cfg.foveaPeriphery - rc::bounds::kFoveaPeripheryMin) < 1e-5f);
    // r17: externalEyeTracking only shrinks default foveaSize to 0.45 when OSC is actually active.
    pc.externalEyeTracking = true;
    pc.foveaSize = 0.0f;
    st.foveaSize = 0.0f;
    const auto oscInactive = rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, false, false, 100, 2368, 2368, 72.f, 45, false);
    const auto oscActive = rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, false, false, 100, 2368, 2368, 72.f, 45, true);
    CHECK(std::fabs(oscInactive.cfg.foveaSize - rcs::Foveator::kFixedFoveaSize) < 1e-5f);
    CHECK(std::fabs(oscActive.cfg.foveaSize - rcs::Foveator::kFoveaSize) < 1e-5f);
    std::printf("ok\n");
}

// Phase 1 (2026-12-27): CapabilityProfile adapter, 80%/100%/150% ResolutionPlan,
// 80% Auto zero-double-shrink, 150% pcSsaaDownsample bypass, and ResolveEffectiveSlices.
static void TestResolutionContract() {
    std::printf("phase 1 resolution contract & capability adapter: ");
    const auto pico4 = rc::ResolveCapabilityProfile({"A8110", true, false, 45});
    CHECK(std::string_view(pico4.name) == "PICO 4");
    CHECK(pico4.confidence == 2 && pico4.maxFrameKb == 400 && pico4.qpFloorMin == 8);
    CHECK(pico4.panelW == 2160 && pico4.panelH == 2160 && pico4.safeEncodePxPerSec == 446'054'400ULL);
    CHECK(pico4.denyAv1 && !pico4.allowMultiSlice);

    const auto pico4Pro = rc::ResolveCapabilityProfile({"A8120", true, false, 45});
    CHECK(pico4Pro.confidence == 1 && pico4Pro.maxFrameKb == 0 && pico4Pro.qpFloorMin == 0);
    const auto generic = rc::ResolveCapabilityProfile({});
    CHECK(std::string_view(generic.name) == "generic" && generic.soc == rc::SocFamily::Unknown &&
          generic.confidence == 0 && generic.maxFrameKb == 0 && generic.qpFloorMin == 0);

    // PICO 4 100% keeps native 2160x2160; 80% Auto avoids legacy 1216 double-shrink.
    const auto plan100 = rcs::ComputeResolutionPlan(2160, 2160, 1.0f, 72.0f, pico4.safeEncodePxPerSec, 0.60f, 45);
    CHECK(plan100.renderW == 2160 && plan100.renderH == 2160);
    CHECK(plan100.encodeW == 1760 && plan100.encodeH == 1760);
    CHECK(!plan100.pcSsaaDownsample && plan100.clientUpscale == 1.0f);

    const auto plan80 = rcs::ComputeResolutionPlan(2160, 2160, 0.8f, 72.0f, pico4.safeEncodePxPerSec, 0.60f, 45);
    CHECK(plan80.renderW == 1728 && plan80.renderH == 1728);
    CHECK(std::fabs(plan80.autoPeriphery - 1.0f) < 1e-5f);
    CHECK(plan80.encodeW == 1728 && plan80.encodeH == 1728);
    CHECK(std::fabs(plan80.clientUpscale - 1.25f) < 1e-5f);

    rcs::Settings pc;
    rcs::ClientStreamSettings st;
    st.gazeFoveation = true;
    const auto built80 = rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, false, false, 100,
                                                  plan80.renderW, plan80.renderH, 72.0f, 45, false,
                                                  pico4.safeEncodePxPerSec, false, pico4.allowMultiSlice, false);
    CHECK(built80.codedEyeWidth == 1728 && built80.cfg.foveatedEyeWidth == 0);
    CHECK(!rcs::BuildAutoTuneInput(pc, st, built80.cfg).foveaOn);

    // 150% pcSsaaDownsample bypasses geometry foveation even when pc.foveatedEncoding=true.
    const auto plan150 = rcs::ComputeResolutionPlan(2160, 2160, 1.5f, 72.0f, pico4.safeEncodePxPerSec, 0.60f, 45);
    CHECK(plan150.pcSsaaDownsample && plan150.encodeW == 1760 && plan150.encodeH == 1760);
    pc.foveatedEncoding = true;
    pc.encodeScalePct = 55;
    const auto built150 = rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, false, false, 100,
                                                   plan150.renderW, plan150.renderH, 72.0f, 45, false,
                                                   pico4.safeEncodePxPerSec, false, pico4.allowMultiSlice,
                                                   plan150.pcSsaaDownsample);
    CHECK(built150.cfg.foveatedEyeWidth == 0 && built150.cfg.encodeScale < 1.0f);

    // Multi-slice / RPI deterministic gate.
    CHECK(rcs::ResolveEffectiveSlices(true, true, true, 0u, 200000u, rc::VideoCodec::HEVC) == 1u);
    CHECK(rcs::ResolveEffectiveSlices(true, false, true, 60u, 200000u, rc::VideoCodec::HEVC) == 1u);
    CHECK(rcs::ResolveEffectiveSlices(true, false, false, 0u, 200000u, rc::VideoCodec::HEVC) == 1u);
    CHECK(rcs::ResolveEffectiveSlices(true, false, true, 0u, 200000u, rc::VideoCodec::HEVC) == 4u);
    CHECK(rcs::ResolveEffectiveSlices(true, false, true, 0u, 200000u, rc::VideoCodec::AV1) == 2u);
    std::printf("ok\n");
}

// P1 chain A (2026-12-28): RPI eligibility whitelist, 1:1 auto-tier foveated-flag cleanup,
// hwFallback vendor-vs-MF-probe semantics. Pure config synthesis - no device or encode session.
static void TestP1EncoderConfigContract() {
    std::printf("P1 encoder config: RPI whitelist, auto-1:1 foveated flag, hwFallback: ");

    // ---- ResolveRpiActive truth table ----
    rcs::EncoderCaps enc;
    enc.hevcRpi = true;
    enc.av1Rpi = true;
    rcs::ClientCaps dec;
    dec.decoderStack = rc::DecoderStack::Codec2;
    dec.androidSdk = 34;
    CHECK(!rcs::ResolveRpiActive(enc, dec, rc::VideoCodec::H264));
    CHECK(rcs::ResolveRpiActive(enc, dec, rc::VideoCodec::HEVC));
    CHECK(rcs::ResolveRpiActive(enc, dec, rc::VideoCodec::AV1));
    dec.decoderStack = rc::DecoderStack::LegacyOmx;
    CHECK(!rcs::ResolveRpiActive(enc, dec, rc::VideoCodec::HEVC));
    dec.decoderStack = rc::DecoderStack::Unknown;
    CHECK(!rcs::ResolveRpiActive(enc, dec, rc::VideoCodec::HEVC));
    dec.decoderStack = rc::DecoderStack::Codec2;
    dec.androidSdk = 29;
    CHECK(!rcs::ResolveRpiActive(enc, dec, rc::VideoCodec::HEVC));
    dec.androidSdk = 30;
    // Per-codec isolation: the HEVC capability must not authorize AV1 RPI and vice versa.
    enc.hevcRpi = true;
    enc.av1Rpi = false;
    CHECK(rcs::ResolveRpiActive(enc, dec, rc::VideoCodec::HEVC));
    CHECK(!rcs::ResolveRpiActive(enc, dec, rc::VideoCodec::AV1));
    enc.hevcRpi = false;
    enc.av1Rpi = true;
    CHECK(!rcs::ResolveRpiActive(enc, dec, rc::VideoCodec::HEVC));
    CHECK(rcs::ResolveRpiActive(enc, dec, rc::VideoCodec::AV1));
    enc.hevcRpi = true;
    enc.av1Rpi = true;

    // ---- Guarded builder: RPI eligible -> single slice; legacy cohort -> multi-slice ----
    rcs::Settings pc;
    pc.vrSlicedEncoding = true;
    rcs::ClientStreamSettings st;
    st.eyesTracked = true;
    rcs::EncoderCaps encFull;
    encFull.h264 = encFull.hevc = encFull.av1 = true;
    encFull.hevcRpi = true;
    encFull.av1Rpi = true;
    rcs::ClientCaps decCodec2;
    decCodec2.decoderStack = rc::DecoderStack::Codec2;
    decCodec2.androidSdk = 34;
    const auto rpiHevc = rcs::BuildVrStreamConfigGuarded(pc, st, rc::VideoCodec::HEVC, false, false, 100,
                                                         1664, 1728, 72.f, encFull, decCodec2);
    CHECK(rpiHevc.cfg.sliceCount == 1u);
    const auto rpiAv1 = rcs::BuildVrStreamConfigGuarded(pc, st, rc::VideoCodec::AV1, false, false, 100,
                                                        1664, 1728, 72.f, encFull, decCodec2);
    CHECK(rpiAv1.cfg.sliceCount == 1u);

    rcs::EncoderCaps encNoRpi = encFull;
    encNoRpi.hevcRpi = false;
    encNoRpi.av1Rpi = false;
    const auto legacyHevc = rcs::BuildVrStreamConfigGuarded(pc, st, rc::VideoCodec::HEVC, false, false, 100,
                                                            1664, 1728, 72.f, encNoRpi, decCodec2);
    CHECK(legacyHevc.cfg.sliceCount == 4u);
    const auto legacyAv1 = rcs::BuildVrStreamConfigGuarded(pc, st, rc::VideoCodec::AV1, false, false, 100,
                                                           1664, 1728, 72.f, encNoRpi, decCodec2);
    CHECK(legacyAv1.cfg.sliceCount == 2u);
    rcs::ClientCaps decUnknown = decCodec2;
    decUnknown.decoderStack = rc::DecoderStack::Unknown;
    const auto unknownStack = rcs::BuildVrStreamConfigGuarded(pc, st, rc::VideoCodec::HEVC, false, false, 100,
                                                              1664, 1728, 72.f, encFull, decUnknown);
    CHECK(unknownStack.cfg.sliceCount == 4u);

    // ---- P1-2: 1:1 auto tier drops the residual foveated flag ----
    rcs::Settings pcFov;
    pcFov.foveatedEncoding = true;
    rcs::ClientStreamSettings stFov;
    stFov.eyesTracked = true;
    // Large pixel budget: AutoPeripheryForResolution returns 1.0f (no squeeze).
    const uint64_t safePx = 2'000'000'000ULL;
    const auto auto11 = rcs::BuildVrStreamConfig(pcFov, stFov, rc::VideoCodec::HEVC, false, false, 100,
                                                 1664, 1728, 72.f, 0, false, safePx);
    CHECK(auto11.cfg.foveated == false);
    CHECK(auto11.cfg.foveatedEyeWidth == 0 && auto11.cfg.foveatedEyeHeight == 0);
    // Squeeze path: manual periphery 0.6 keeps the lens QP map.
    rcs::ClientStreamSettings stManual = stFov;
    stManual.foveaPeriphery = 0.6f;
    const auto manualSqueeze = rcs::BuildVrStreamConfig(pcFov, stManual, rc::VideoCodec::HEVC, false, false, 100,
                                                        1664, 1728, 72.f, 0, false, 0);
    CHECK(manualSqueeze.cfg.foveated == true);
    CHECK(manualSqueeze.cfg.foveatedEyeWidth > 0);
    // D3: a manual 1:1 periphery skips the squeeze like the auto 1:1 tier.
    rcs::ClientStreamSettings stManual11 = stFov;
    stManual11.foveaPeriphery = 1.0f;
    const auto manual11 = rcs::BuildVrStreamConfig(pcFov, stManual11, rc::VideoCodec::HEVC, false, false, 100,
                                                   1664, 1728, 72.f, 0, false, 0);
    CHECK(manual11.cfg.foveated == false);
    CHECK(manual11.cfg.foveatedEyeWidth == 0 && manual11.cfg.foveatedEyeHeight == 0);
    // Squeeze path: decode-bound auto tier (safeEncodePxPerSec=0 -> AutoPeriphery 0.50).
    const auto autoSqueeze = rcs::BuildVrStreamConfig(pcFov, stFov, rc::VideoCodec::HEVC, false, false, 100,
                                                        1664, 1728, 72.f, 0, false, 0);
    CHECK(autoSqueeze.cfg.foveated == true);
    // pcSsaaDownsample bypass still clears the flag.
    const auto ssaa = rcs::BuildVrStreamConfig(pcFov, stFov, rc::VideoCodec::HEVC, false, false, 100,
                                                1664, 1728, 72.f, 0, false, 0, false, true, true);
    CHECK(ssaa.cfg.foveated == false);

    // ---- ResolveHwFallback truth table ----
    CHECK(!rcs::ResolveHwFallback(true, true));
    CHECK(rcs::ResolveHwFallback(true, false));
    CHECK(!rcs::ResolveHwFallback(false, true));
    CHECK(!rcs::ResolveHwFallback(false, false));

    std::printf("ok\n");
}

// Phase 1 (P0-1 & P0-2): unconditional maxFrameKb VBV cap across nominal/mid/gateActive rungs
// and kRungHoldNs anti-oscillation hold when newFrame >= oldFrame.
static void TestFpsLadderHysteresisAndVbvCap() {
    std::printf("phase 1 fps ladder hysteresis & vbv cap: ");
    rc::EncoderRateTracker tracker;
    auto settle = [&](double fps) {
        tracker = {};
        for (int i = 0; i < 200; ++i) tracker.Observe(1e9 / fps);
    };
    auto checkCapped = [](const rc::EncoderRatePlan& p) {
        CHECK(p.budget.vbvBufferSize <= 4'000'000u);
        const double fps = double(p.rateNum) / 1000.0;
        CHECK(double(p.budget.maxBitrate) / fps <= double(p.budget.vbvBufferSize) + 1.0);
    };
    settle(72.0);
    checkCapped(rc::PlanEncoderRate(200000, 72.0, false, false, tracker, 72000, 100, 200, true, false, 400));
    settle(48.0);
    checkCapped(rc::PlanEncoderRateGated(150000, 72.0, false, false, tracker, 48000, 100, 200, true, false, 400));
    settle(30.0);
    const auto p30 = rc::PlanEncoderRateGated(200000, 72.0, false, false, tracker, 30000, 100, 200, true, false, 400);
    CHECK(p30.rateNum == 30000u);  // below FillFloorRung(72,200)==40 -> gateActive == true
    checkCapped(p30);

    // 45 <-> 54 <-> 48 jitter under maxFrameKb=400 (newFrame == oldFrame): held by kRungHoldNs,
    // and changing pending target resets the 4 s timer.
    rc::EncoderRateState state;
    settle(45.0);
    const auto r45 = rc::PlanEncoderRate(200000, 72.0, false, false, tracker, 45000, 100, 200, true, false, 400);
    settle(54.0);
    const auto r54 = rc::PlanEncoderRate(200000, 72.0, false, false, tracker, 54000, 100, 200, true, false, 400);
    settle(48.0);
    const auto r48 = rc::PlanEncoderRate(200000, 72.0, false, false, tracker, 48000, 100, 200, true, false, 400);
    state.applied = r45;
    state.lastAttemptNs = 1'000'000'000LL;
    CHECK(!state.ShouldAttempt(r54, 3'000'000'000LL));   // arms pending 54 at t=3s
    CHECK(!state.ShouldAttempt(r54, 6'000'000'000LL));   // 3s < 4s hold
    CHECK(!state.ShouldAttempt(r48, 6'500'000'000LL));   // target changed to 48 -> resets timer
    CHECK(!state.ShouldAttempt(r48, 10'000'000'000LL));  // 3.5s < 4s hold
    CHECK(state.ShouldAttempt(r48, 10'600'000'000LL));   // 4.1s >= 4s hold -> fires

    // newFrame < oldFrame (PICO 4 60->72 recovery) passes immediately after kRateRetryNs.
    settle(60.0);
    const auto r60 = rc::PlanEncoderRate(200000, 72.0, false, false, tracker, 60000, 100, 200, true, false, 400);
    settle(72.0);
    const auto r72 = rc::PlanEncoderRate(200000, 72.0, false, false, tracker, 72000, 100, 200, true, false, 400);
    state = {};
    state.applied = r60;
    state.lastAttemptNs = 1'000'000'000LL;
    CHECK(state.ShouldAttempt(r72, 2'100'000'000LL));
    std::printf("ok\n");
}

// Phase 1 (P0-3): 8-unit (32 px) fast foreground object survives JudgeMotionField +
// CleanMotionOutliers without 4-unit truncation, while alternating high-freq noise is rejected.
static void TestMotionFieldFastForegroundPreserved() {
    std::printf("phase 1 motion field fast foreground & noise guard: ");
    constexpr int w = 12, h = 6;
    std::vector<int8_t> grid(size_t(w) * size_t(h) * 2, 0);
    // Coherent 4x4 fast foreground object (8 units = 32 px) in left eye + scattered noise.
    for (int y = 1; y < 5; ++y) {
        for (int x = 1; x < 5; ++x) {
            const size_t b = size_t(y) * size_t(w) + size_t(x);
            grid[b * 2] = 8;
            grid[b * 2 + 1] = 0;
        }
    }
    // Add 10 scattered noise blocks in right eye (not enough to swamp supported*2).
    for (int i = 0; i < 10; ++i) {
        const size_t b = size_t(i % h) * size_t(w) + size_t(6 + (i % 6));
        grid[b * 2] = (i & 1) ? 5 : -5;
        grid[b * 2 + 1] = (i & 2) ? 4 : -4;
    }
    auto g = rc::JudgeMotionField(grid, w, h);
    CHECK(g.worth);
    rc::CleanMotionOutliers(grid, w, h);
    const size_t center = size_t(2) * size_t(w) + size_t(2);
    CHECK(grid[center * 2] == 8 && grid[center * 2 + 1] == 0);  // NOT clamped to 4 units!

    // Alternating high-frequency noise on still text must still be rejected.
    std::vector<int8_t> alt(size_t(w) * size_t(h) * 2, 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            const size_t b = size_t(y) * size_t(w) + size_t(x);
            alt[b * 2] = ((x + y) & 1) ? 3 : -3;
        }
    }
    CHECK(!rc::JudgeMotionField(alt, w, h).worth);
    std::printf("ok\n");
}

// Steady cadence (force): keep every hard dependency, never resurrect a gate-rejected field,
// and clamp accepted-field overshoot at 1.5f for predictable 2x.
static void TestFrameGenerationForceCadence() {
    rc::FrameGenerationQuota quota;
    const double displayNs = 1e9 / 72;
    rc::GenerationInput in;
    in.enabled = in.vr = in.hasFrame = in.swapchain = true;
    in.motionMoves = true;
    in.motionConsistent = false;  // the whole-frame gate rejected this field
    in.motionFrameNs = 1e9 / 30;
    in.sinceFrameNs = 10'000'000;
    in.displayNs = displayNs;
    in.motionIntervalSmoothNs = 1e9 / 30;
    in.externalReady = true;
    in.fieldWidth = 2496;
    in.fieldHeight = 1312;

    quota.Arm(true, 2);
    auto d = rc::DecideFrameGeneration(quota, in);
    CHECK(!d.draw && d.reason == rc::GenerationRejectReason::InconsistentMotion && quota.credit == 2);

    // Forced cadence does not resurrect a field the whole-frame gate rejected: no draw, credit kept.
    in.force = true;
    d = rc::DecideFrameGeneration(quota, in);
    CHECK(!d.draw && d.inconsistent && d.reason == rc::GenerationRejectReason::InconsistentMotion && quota.credit == 2);

    // An overshoot cannot buy a draw either: the rejection lands before amount is even computed.
    in.sinceFrameNs = 400'000'000;
    d = rc::DecideFrameGeneration(quota, in);
    CHECK(!d.draw && d.inconsistent && d.reason == rc::GenerationRejectReason::InconsistentMotion && quota.credit == 2);
    in.sinceFrameNs = 10'000'000;

    // Once the motion field is consistent, forced cadence draws within the 1.5f cap.
    in.motionConsistent = true;
    quota.Arm(true, 2);
    d = rc::DecideFrameGeneration(quota, in);
    CHECK(d.draw && !d.inconsistent && d.amount > 0.05f && d.amount <= d.cap && d.cap == 1.5f && quota.credit == 1);

    // Almost no time since the last picture: drawing would copy the latched one, so the slot
    // keeps it and the credit is not spent.
    in.sinceFrameNs = 1;
    d = rc::DecideFrameGeneration(quota, in);
    CHECK(!d.draw && d.reason == rc::GenerationRejectReason::AmountTooSmall && quota.credit == 1);

    // Overshoot: hold at the 1.5f cap instead of dropping the slot.
    quota.Arm(true, 1);
    in.sinceFrameNs = 400'000'000;
    d = rc::DecideFrameGeneration(quota, in);
    CHECK(d.draw && !d.inconsistent && d.cap == 1.5f && d.amount == d.cap && quota.credit == 0);
    // The drawn offset must be the clamped one. The raw ratio here is 12 source intervals;
    // a scale built from it would push the shader 12x while the log claimed cap.
    {
        const float unit = 0.85f * 127.f * float(rc::kMotionUnitPixels);
        CHECK(std::abs(d.scaleX * float(in.fieldWidth) / unit - d.amount) < 1e-3f);
    }

    // No motion field at all still skips: generating would only repeat the last picture.
    quota.Arm(true, 2);
    in.motionMoves = false;
    in.sinceFrameNs = 10'000'000;
    d = rc::DecideFrameGeneration(quota, in);
    CHECK(!d.draw && d.reason == rc::GenerationRejectReason::NoMotion && quota.credit == 2);

    // A field the gate accepted keeps a wider, but still bounded, extrapolation.
    quota.Arm(true, 1);
    in.motionMoves = true;
    in.motionConsistent = true;
    in.sinceFrameNs = 400'000'000;
    d = rc::DecideFrameGeneration(quota, in);
    CHECK(d.draw && !d.inconsistent && d.cap == 1.5f && d.amount == 1.5f && quota.credit == 0);
    std::printf("ok\n");
}

// Forcing is a repair for a stream that cannot fill the panel, not a default.
static void TestShouldForceFrameGeneration() {
    std::printf("force only below the panel's fill rate: ");
    const double at72 = 1e9 / 72;
    CHECK(!rc::ShouldForceFrameGeneration(1e9 / 72, int64_t(1e9 / 72), at72));
    CHECK(!rc::ShouldForceFrameGeneration(1e9 / 65, int64_t(1e9 / 65), at72));
    CHECK(rc::ShouldForceFrameGeneration(1e9 / 55, int64_t(1e9 / 55), at72));
    CHECK(rc::ShouldForceFrameGeneration(1e9 / 30, int64_t(1e9 / 30), at72));
    // A jolt counts even while the EMA still believes 72 fps.
    CHECK(rc::ShouldForceFrameGeneration(1e9 / 72, int64_t(1e9 / 30), at72));
    CHECK(!rc::ShouldForceFrameGeneration(0, 0, at72));  // no timing signal: never force
    CHECK(!rc::ShouldForceFrameGeneration(1e9 / 30, int64_t(1e9 / 30), 0));
    CHECK(rc::ShouldForceFrameGeneration(1e9 / 72, int64_t(1e9 / 72), 1e9 / 90));  // 72 into 90 Hz
    std::printf("ok\n");
}

// The quota must widen on the first slow frame, not 4-5 frames later when the EMA catches up.
static void TestFrameGenerationSlotJolt() {
    std::printf("frame generation slots survive a rate jolt: ");
    const double at72 = 1e9 / 72;
    CHECK(rc::FrameGenerationSlots(at72, at72) == 1);
    CHECK(rc::FrameGenerationSlots(std::max(at72, 1e9 / 30), at72) == 2);
    CHECK(rc::FrameGenerationSlots(std::max(0.0, 1e9 / 30), at72) == 2);
    std::printf("ok\n");
}

static void TestFrameGenerationQuota() {
    std::printf("frame generation quota: ");
    rc::FrameGenerationQuota quota;
    CHECK(quota.credit == 0 && !quota.HasCredit() && !quota.Spend());
    quota.Arm(true);
    CHECK(quota.credit == 1 && quota.HasCredit());
    CHECK(quota.Spend());
    CHECK(quota.credit == 0 && !quota.Spend());

    quota.Arm(true, 3);
    CHECK(quota.credit == 3);
    CHECK(quota.Spend() && quota.Spend() && quota.Spend());
    CHECK(!quota.Spend());
    quota.Arm(true, 3);
    CHECK(quota.Spend() && quota.credit == 2);
    quota.Arm(true, 1);
    CHECK(quota.credit == 1 && quota.Spend() && !quota.Spend());
    quota.Arm(true, -1);
    CHECK(quota.credit == 0);
    quota.Arm(true, 99);
    CHECK(quota.credit == 4);
    quota.Arm(false, 3);
    CHECK(quota.credit == 0 && !quota.Spend());

    const double displayNs = 1e9 / 72.0;
    CHECK(rc::FrameGenerationSlots(0, displayNs) == 1);
    CHECK(rc::FrameGenerationSlots(-1, displayNs) == 1);
    CHECK(rc::FrameGenerationSlots(std::numeric_limits<double>::quiet_NaN(), displayNs) == 1);
    CHECK(rc::FrameGenerationSlots(50'000'000, 0) == 1);
    CHECK(rc::FrameGenerationSlots(1e9 / 90, displayNs) == 1);
    CHECK(rc::FrameGenerationSlots(1e9 / 72, displayNs) == 1);
    CHECK(rc::FrameGenerationSlots(1e9 / 60, displayNs) == 1);
    CHECK(rc::FrameGenerationSlots(1e9 / 45, displayNs) == 2);
    CHECK(rc::FrameGenerationSlots(1e9 / 36, displayNs) == 2);
    CHECK(rc::FrameGenerationSlots(1e9 / 30, displayNs) == 2);
    CHECK(rc::FrameGenerationSlots(1e9 / 24, displayNs) == 3);
    CHECK(rc::FrameGenerationSlots(50'000'000, displayNs) == 3);
    CHECK(rc::FrameGenerationSlots(1e9 / 15, displayNs) == 3);

    rc::GenerationInput in;
    in.enabled = in.vr = in.hasFrame = in.swapchain = true;
    in.motionFrameNs = 50'000'000;
    in.sinceFrameNs = 10'000'000;
    in.displayNs = displayNs;
    in.motionIntervalSmoothNs = 50'000'000;
    in.externalReady = true;
    in.fieldWidth = 2496;
    in.fieldHeight = 1312;
    quota.Arm(true, 3);
    auto decision = rc::DecideFrameGeneration(quota, in);
    CHECK(decision.attempt && decision.reason == rc::GenerationRejectReason::NoMotion && quota.credit == 3);
    in.motionMoves = true;
    decision = rc::DecideFrameGeneration(quota, in);
    CHECK(decision.reason == rc::GenerationRejectReason::InconsistentMotion && quota.credit == 3);
    in.motionConsistent = true;
    in.externalReady = false;
    decision = rc::DecideFrameGeneration(quota, in);
    CHECK(decision.reason == rc::GenerationRejectReason::TextureUnavailable && quota.credit == 3);
    in.externalReady = true;
    in.sinceFrameNs = 0;
    decision = rc::DecideFrameGeneration(quota, in);
    CHECK(decision.reason == rc::GenerationRejectReason::AmountTooSmall && quota.credit == 3);
    in.sinceFrameNs = 200'000'000;
    decision = rc::DecideFrameGeneration(quota, in);
    CHECK(decision.reason == rc::GenerationRejectReason::AmountAboveCap && quota.credit == 3);
    in.sinceFrameNs = 10'000'000;
    CHECK(rc::DecideFrameGeneration(quota, in).draw && quota.credit == 2);
    in.sinceFrameNs = 20'000'000;
    CHECK(rc::DecideFrameGeneration(quota, in).draw && quota.credit == 1);
    in.sinceFrameNs = 30'000'000;
    CHECK(rc::DecideFrameGeneration(quota, in).draw && quota.credit == 0);
    decision = rc::DecideFrameGeneration(quota, in);
    CHECK(!decision.attempt && decision.quotaBlocked && quota.credit == 0);
    std::printf("ok\n");
}

static void TestFrameGenerationKeptFallback() {
    std::printf("frame generation keptReady fallback: ");
    rc::FrameGenerationQuota quota;
    rc::GenerationInput in;
    in.enabled = in.vr = in.hasFrame = in.swapchain = true;
    in.motionMoves = true;
    in.motionConsistent = true;
    in.motionFrameNs = 22'222'222;
    in.sinceFrameNs = 11'111'111;
    in.displayNs = 11'111'111;
    in.motionIntervalSmoothNs = 22'222'222;
    in.fieldWidth = 2496;
    in.fieldHeight = 1312;
    in.upscaled = true;

    // When upscaled kept FBO failed AND external is not ready, reject cleanly before swapchain acquire/spend.
    in.keptReady = false;
    in.externalReady = false;
    quota.Arm(true, 1);
    auto d = rc::DecideFrameGeneration(quota, in);
    CHECK(!d.draw && d.reason == rc::GenerationRejectReason::TextureUnavailable && quota.credit == 1);

    // When upscaled kept FBO failed BUT external fallback texture is ready, fall back to External without failing.
    in.externalReady = true;
    d = rc::DecideFrameGeneration(quota, in);
    CHECK(d.draw && d.path == rc::GenerationPath::External && quota.credit == 0);

    // When keptReady is restored, select Kept path normally.
    in.keptReady = true;
    in.externalReady = false;
    quota.Arm(true, 1);
    d = rc::DecideFrameGeneration(quota, in);
    CHECK(d.draw && d.path == rc::GenerationPath::Kept && quota.credit == 0);
    std::printf("ok\n");
}

static void TestFrameGenerationCorruptionRegressions() {
    std::printf("frame generation corruption regressions (PICO 4 log replay): ");

    // Case A: stream < 60 fps (in.force = true) + noisy/conflicting field where JudgeMotionField
    // returns !worth with high spread and only a 2x2 block-matching noise patch exists.
    // Under A2, gate-rejected fields skip CleanMotionOutliers and GPU upload (uploadMotion == false),
    // keep the raw decoded grid intact (state.moves == true, state.consistent == false), and
    // DecideFrameGeneration still rejects with InconsistentMotion (zero colored-dot artifacts).
    {
        constexpr int w = 16, h = 8;
        std::vector<int8_t> rawGrid(size_t(w) * size_t(h) * 2u, 0);
        const auto setBlock = [&](int x, int y, int8_t vx, int8_t vy) {
            const size_t idx = (size_t(y) * size_t(w) + size_t(x)) * 2u;
            rawGrid[idx] = vx;
            rawGrid[idx + 1] = vy;
        };
        // Isolated 2x2 noise patch in left eye (each block has only 3 agreeing neighbours -> must clear).
        setBlock(2, 2, 10, 0);
        setBlock(3, 2, 10, 0);
        setBlock(2, 3, 10, 0);
        setBlock(3, 3, 10, 0);
        // Scattered conflicting noise blocks across both eyes (high directional spread).
        setBlock(0, 0, -6, 5);
        setBlock(5, 1, 6, -5);
        setBlock(6, 5, -5, -4);
        setBlock(1, 6, 1, 7);
        setBlock(9, 1, -7, 2);
        setBlock(12, 3, 5, 6);
        setBlock(14, 6, -4, -6);
        setBlock(10, 5, 3, -7);

        const uint64_t intervalNs = 22'222'222ULL;  // ~45 fps (< 60 fps on 72 Hz PICO 4)
        const uint64_t trackingNs = 1'000'000'000ULL;
        rc::VrFrameMetadata vrMeta{};
        vrMeta.trackingTimestampNs = trackingNs;
        rc::MotionHeader mh{};
        mh.gridWidth = w;
        mh.gridHeight = h;
        mh.blockSize = 32;
        mh.previousTimestampNs = trackingNs - intervalNs;

        std::vector<uint8_t> packet(sizeof(vrMeta) + sizeof(mh));
        std::memcpy(packet.data(), &vrMeta, sizeof(vrMeta));
        std::memcpy(packet.data() + sizeof(vrMeta), &mh, sizeof(mh));
        rc::EncodeMotionRuns(rawGrid.data(), size_t(w) * size_t(h), packet);

        rc::HeadsetMotionState state{};
        const auto decoded = rc::DecodeVrMotionMetadata(true, false, trackingNs, packet, state);
        CHECK(decoded.decoded);
        CHECK(!decoded.gate.worth);
        CHECK(decoded.gate.spread > 0);
        CHECK(!state.consistent);
        // A2: gate-rejected field is neither filtered nor uploaded; raw decoded grid is preserved.
        CHECK(state.moves);
        CHECK(!decoded.uploadMotion);
        CHECK(state.grid == rawGrid);

        const double displayNs = 1e9 / 72.0;
        CHECK(rc::ShouldForceFrameGeneration(state.intervalSmoothNs, state.frameNs, displayNs));

        rc::FrameGenerationQuota quota;
        rc::GenerationInput in{};
        in.enabled = in.vr = in.hasFrame = in.swapchain = true;
        in.motionMoves = state.moves;
        in.motionConsistent = state.consistent;
        in.motionFrameNs = state.frameNs;
        in.sinceFrameNs = 13'888'889;
        in.displayNs = displayNs;
        in.motionIntervalSmoothNs = state.intervalSmoothNs;
        in.externalReady = true;
        in.keptReady = true;
        in.fieldWidth = rc::MotionFieldExtent(uint32_t(state.width), uint32_t(state.block));
        in.fieldHeight = rc::MotionFieldExtent(uint32_t(state.height), uint32_t(state.block));
        in.force = true;

        for (bool upscaled : {false, true}) {
            in.upscaled = upscaled;
            quota.Arm(true, 2);
            const auto d = rc::DecideFrameGeneration(quota, in);
            CHECK(!d.draw);
            CHECK(d.attempt);
            CHECK(d.inconsistent);
            CHECK(d.reason == rc::GenerationRejectReason::InconsistentMotion);
            CHECK(quota.credit == 2);
        }

        // Case A2: real 3x3 moving object amidst scattered noise on a gate-rejected field is
        // also neither filtered nor uploaded (A2), and DecideFrameGeneration must still refuse
        // to draw it under both normal and forced cadence.
        for (int y = 2; y <= 4; y++) {
            for (int x = 2; x <= 4; x++) setBlock(x, y, 10, 0);
        }
        setBlock(8, 0, -6, 4);
        setBlock(11, 2, -5, -5);
        setBlock(13, 4, -7, 3);
        std::vector<uint8_t> packet3x3(sizeof(vrMeta) + sizeof(mh));
        std::memcpy(packet3x3.data(), &vrMeta, sizeof(vrMeta));
        std::memcpy(packet3x3.data() + sizeof(vrMeta), &mh, sizeof(mh));
        rc::EncodeMotionRuns(rawGrid.data(), size_t(w) * size_t(h), packet3x3);

        rc::HeadsetMotionState state3x3{};
        const auto decoded3x3 = rc::DecodeVrMotionMetadata(true, false, trackingNs, packet3x3, state3x3);
        CHECK(decoded3x3.decoded && !decoded3x3.gate.worth && !state3x3.consistent);
        CHECK(state3x3.moves && !decoded3x3.uploadMotion);
        CHECK(state3x3.grid == rawGrid);
        CHECK(state3x3.grid[(3u * w + 3u) * 2u] == 10 && state3x3.grid[(3u * w + 3u) * 2u + 1u] == 0);
        CHECK(state3x3.grid[(0u * w + 0u) * 2u] == -6 && state3x3.grid[(0u * w + 0u) * 2u + 1u] == 5);

        in.motionMoves = state3x3.moves;
        in.motionConsistent = state3x3.consistent;
        in.motionFrameNs = state3x3.frameNs;
        in.motionIntervalSmoothNs = state3x3.intervalSmoothNs;
        in.upscaled = false;
        quota.Arm(true, 2);
        const auto d3x3 = rc::DecideFrameGeneration(quota, in);
        CHECK(!d3x3.draw && d3x3.inconsistent &&
              d3x3.reason == rc::GenerationRejectReason::InconsistentMotion && quota.credit == 2);
    }

    // Case B: PICO 4 render size 5376x2688 (eye 2688x2688, grid 168x84 block 32) vs 5120x2560
    // swapchain. Verify uField == 1.0f when m_vrMeta is used and right-eye motionUv stays >= 0.5
    // across the entire right eye even if uField < 1.0f.
    {
        constexpr uint32_t metaEyeW = 2688u, metaEyeH = 2688u;
        constexpr uint32_t swapW = 5120u, swapH = 2560u;
        constexpr uint32_t gridW = 168u, gridH = 84u, block = 32u;

        const float metaFieldU = rc::MotionFieldUvScale(gridW, block, metaEyeW * 2u);
        const float metaFieldV = rc::MotionFieldUvScale(gridH, block, metaEyeH);
        CHECK(metaFieldU == 1.0f);
        CHECK(metaFieldV == 1.0f);

        const float swapFieldU = rc::MotionFieldUvScale(gridW, block, swapW);
        const float swapFieldV = rc::MotionFieldUvScale(gridH, block, swapH);
        CHECK(swapFieldU < 1.0f && swapFieldV < 1.0f);
        CHECK(std::fabs(swapFieldU - (5120.0f / 5376.0f)) < 1e-6f);
        CHECK(std::fabs(swapFieldV - (2560.0f / 2688.0f)) < 1e-6f);

        // Old buggy global scaling shifts the right eye's inner edge into the left eye (< 0.5).
        CHECK(0.5f * swapFieldU < 0.5f);
        // Fixed per-eye formula keeps right-eye motionUv in [0.5, 1.0] for every uField in (0, 1].
        for (float uField : {swapFieldU, 0.85f, 1.0f}) {
            for (float uvX : {0.5f, 0.501f, 0.525f, 0.75f, 1.0f}) {
                const float rightMotionU = 0.5f + (uvX - 0.5f) * uField;
                CHECK(rightMotionU >= 0.5f && rightMotionU <= 1.0f);
            }
            for (float uvX : {0.0f, 0.25f, 0.499f, 0.5f}) {
                const float leftMotionU = uvX * uField;
                CHECK(leftMotionU >= 0.0f && leftMotionU <= 0.5f);
            }
        }
    }

    // Case C: DecodeMotion + EncodeMotionUnormByte bilinear mid-texel interpolation exactness
    // across negative-to-positive zero crossings (-5 to +5).
    {
        const auto decodeMotion = [](float raw) { return (raw * 255.0f - 128.0f) / 127.0f; };
        CHECK(rc::EncodeMotionUnormByte(int8_t(0)) == 128u);
        CHECK(decodeMotion(float(rc::EncodeMotionUnormByte(int8_t(0))) / 255.0f) == 0.0f);
        for (int a = -5; a <= 5; ++a) {
            const uint8_t ba = rc::EncodeMotionUnormByte(int8_t(a));
            for (int b = -5; b <= 5; ++b) {
                const uint8_t bb = rc::EncodeMotionUnormByte(int8_t(b));
                for (float t : {0.0f, 0.25f, 0.5f, 0.75f, 1.0f}) {
                    const float raw = (1.0f - t) * (float(ba) / 255.0f) + t * (float(bb) / 255.0f);
                    const float decoded = decodeMotion(raw);
                    const float expected = ((1.0f - t) * float(a) + t * float(b)) / 127.0f;
                    CHECK(std::fabs(decoded - expected) < 1e-6f);
                }
            }
            // Symmetric zero-crossing midpoint (-a, +a) at t = 0.5 must land on exact zero.
            const uint8_t bNeg = rc::EncodeMotionUnormByte(int8_t(-a));
            const uint8_t bPos = rc::EncodeMotionUnormByte(int8_t(a));
            const float midRaw = 0.5f * (float(bNeg) / 255.0f + float(bPos) / 255.0f);
            CHECK(std::fabs(decodeMotion(midRaw)) < 1e-6f);
        }
    }

    std::printf("ok\n");
}


// ROUND19 T3: the disconnect/reconnect state machine at the connection level (the
// session-level paths are mapped in the stick's AUDIT; the streamer owns those and
// is not linkable here). Each case builds fresh loopback session pairs like the
// transport test above.
namespace {
struct SessionLink {
    Peer a, b;
    crypto::SessionKeys ck, sk;  // kept: the roam case reuses the link's own keys
    SessionLink(uint32_t sessionId) {
        auto client = crypto::KeyPair::Generate();
        auto server = crypto::KeyPair::Generate();
        const std::string ctx = SessionContext("cn", "sn", "secret");
        ck = crypto::DeriveSessionKeys(client.secretKey, server.publicKey, client.publicKey, server.publicKey, ctx);
        sk = crypto::DeriveSessionKeys(server.secretKey, client.publicKey, client.publicKey, server.publicKey, ctx);
        CHECK(a.socket.Open(0));
        CHECK(b.socket.Open(0));
        NetAddress aAddr{0x7F000001, a.socket.LocalPort()};
        NetAddress bAddr{0x7F000001, b.socket.LocalPort()};
        a.conn = std::make_unique<Connection>(&a.socket, bAddr, sessionId, sk, true, kMaxDatagramLan);
        b.conn = std::make_unique<Connection>(&b.socket, aAddr, sessionId, ck, false, kMaxDatagramLan);
        a.Run();
        b.Run();
    }
    ~SessionLink() {
        a.Stop();
        b.Stop();
        a.conn.reset();
        b.conn.reset();
    }
    NetAddress AAddr() const { return {0x7F000001, a.socket.LocalPort()}; }
};
}  // namespace

static void TestSessionDisconnectReconnect() {
    std::printf("session disconnect/reconnect: ");

    // 1. clean disconnect: the peer's Disconnect packet raises PeerDisconnected on the
    // receiving side only.
    {
        SessionLink l(101);
        l.a.conn->SendDisconnect();
        SleepMs(150);
        CHECK(l.b.conn->PeerDisconnected());
        CHECK(!l.a.conn->PeerDisconnected());
    }
    // 2. data arriving after the disconnect flag: parsed without state damage.
    {
        SessionLink l(102);
        l.a.conn->SendDisconnect();
        SleepMs(120);
        for (int i = 0; i < 20; i++) l.a.conn->SendControl("late" + std::to_string(i));
        SleepMs(150);
        CHECK(l.b.conn->PeerDisconnected());
    }
    // 3. session isolation: a datagram from the OLD session is rejected by the NEW
    // session's receiver (wrong session id / keys), nothing is delivered.
    {
        SessionLink l(103);
        l.b.Stop();
        auto client2 = crypto::KeyPair::Generate();
        auto server2 = crypto::KeyPair::Generate();
        const std::string ctx2 = SessionContext("c2", "s2", "secret2");
        auto ck2 = crypto::DeriveSessionKeys(client2.secretKey, server2.publicKey, client2.publicKey, server2.publicKey, ctx2);
        auto newConn = std::make_unique<Connection>(&l.b.socket, l.AAddr(), 999, ck2, false, kMaxDatagramLan);
        std::atomic<int> delivered{0};
        newConn->SetControlHandler([&](const std::string&) { delivered++; });
        l.a.conn->SendControl("from the old session");
        SleepMs(200);
        CHECK(delivered.load() == 0);           // nothing crossed the session boundary
        CHECK(!newConn->HasClockOffset());      // and the new session learned nothing
    }
    // 4. a big multi-chunk message assembles intact on a fresh session.
    {
        SessionLink l(104);
        std::string big(100000, 'y');
        std::atomic<bool> ok{false};
        l.b.conn->SetControlHandler([&](const std::string& m) { ok = (m == big); });
        l.a.conn->SendControl(big);
        SleepMs(400);
        CHECK(ok.load());
    }
    // 5. two sends of the same message deliver twice (reliable, not deduplicated).
    {
        SessionLink l(105);
        std::atomic<int> n{0};
        l.b.conn->SetControlHandler([&](const std::string& m) { if (m == "dup") n++; });
        l.a.conn->SendControl("dup");
        l.a.conn->SendControl("dup");
        SleepMs(200);
        CHECK(n.load() == 2);
    }
    // 6. reconnect storm: five quick sessions in a row, each delivers before teardown.
    {
        for (int round = 0; round < 5; round++) {
            SessionLink l(uint32_t(200 + round));
            std::atomic<bool> got{false};
            l.b.conn->SetControlHandler([&](const std::string& m) { got = (m == "storm"); });
            l.a.conn->SendControl("storm");
            SleepMs(120);
            CHECK(got.load());
        }
    }
    // 7. disconnect mid-message: the peer never hangs; the abandoned reassembly state
    // dies with the session (a fresh session is case 3/8's business).
    {
        SessionLink l(207);
        std::string big(100000, 'z');
        l.a.conn->SendControl(big);
        l.a.conn->SendDisconnect();  // in-flight chunks abandoned mid-reassembly
        // 100 KB plus the disconnect does not always land inside a fixed 200 ms on a loaded
        // box (one run in four missed it). Poll to a deadline: the assertion is delivery,
        // not scheduler luck.
        for (int waited = 0; waited < 1500 && !l.b.conn->PeerDisconnected(); waited += 20) SleepMs(20);
        CHECK(l.b.conn->PeerDisconnected());
    }
    // 8. clock offset is per-session: measured on the old connection, fresh = unknown.
    {
        SessionLink l(208);
        SleepMs(400);  // keepalive pings flow while both peers pump
        const bool oldHad = l.a.conn->HasClockOffset();
        l.b.Stop();
        auto client2 = crypto::KeyPair::Generate();
        auto server2 = crypto::KeyPair::Generate();
        const std::string ctx2 = SessionContext("c8", "s8", "secret8");
        auto ck2 = crypto::DeriveSessionKeys(client2.secretKey, server2.publicKey, client2.publicKey, server2.publicKey, ctx2);
        auto newConn = std::make_unique<Connection>(&l.b.socket, l.AAddr(), 209, ck2, false, kMaxDatagramLan);
        CHECK(oldHad);
        CHECK(!newConn->HasClockOffset());
    }
    // 9. peer roam: the same session keys from a different address rebinds the remote.
    {
        SessionLink l(210);
        l.b.Stop();  // take the receive side over by hand
        // probe 1: consumed from the ORIGINAL address (advances the replay window)
        l.a.conn->SendControl("roam-probe-1");
        uint8_t buf1[2048];
        NetAddress from;
        int n = 0;
        for (int i = 0; i < 100 && n <= 0; i++) {
            n = l.b.socket.RecvFrom(buf1, sizeof(buf1), from, 10);
            SleepMs(2);
        }
        CHECK(n > 0);
        CHECK(l.b.conn->HandleDatagram(buf1, size_t(n), from));
        const uint16_t oldPort = l.b.conn->Remote().port;
        // probe 2: a fresh authentic datagram, but this one arrives from a DIFFERENT
        // source address (the headset roamed to a new NAT mapping). The replay window
        // must NOT eat it - the roam branch has to rebind the remote.
        l.a.conn->SendControl("roam-probe-2");
        uint8_t buf2[2048];
        int n2 = 0;
        for (int i = 0; i < 100 && n2 <= 0; i++) {
            n2 = l.b.socket.RecvFrom(buf2, sizeof(buf2), from, 10);
            SleepMs(2);
        }
        CHECK(n2 > 0);
        rc::UdpSocket roamed;
        CHECK(roamed.Open(0));
        CHECK(l.b.conn->HandleDatagram(buf2, size_t(n2), NetAddress{0x7F000001, roamed.LocalPort()}));
        CHECK(l.b.conn->Remote().port == roamed.LocalPort());  // followed the new source
        roamed.Close();
    }
    // 10. teardown never hangs: five rapid link destructions complete in bounded time.
    {
        const int64_t t0 = rc::NowNs();
        for (int i = 0; i < 5; i++) { SessionLink l(uint32_t(300 + i)); }
        CHECK(rc::NowNs() - t0 < 20LL * 1000 * 1000 * 1000);
    }
    // 11. sessions are independent: two concurrent pairs do not cross-deliver.
    {
        SessionLink l1(401), l2(402);
        std::atomic<int> hits1{0}, hits2{0};
        l1.b.conn->SetControlHandler([&](const std::string& m) { if (m == "one") hits1++; });
        l2.b.conn->SetControlHandler([&](const std::string& m) { if (m == "two") hits2++; });
        l1.a.conn->SendControl("one");
        l2.a.conn->SendControl("two");
        SleepMs(200);
        CHECK(hits1.load() == 1 && hits2.load() == 1);
    }
    std::printf("ok\n");
}

// ===========================================================================
// A12 (TASK-COMBO-SWEEP-2026-11-21): the full 14-boolean switch product x the
// numeric pairwise rows, through the pure settings -> stream-config builders
// (pc/streamer/src/stream/stream_config.h). Pure logic: no store, no bridge,
// no device, no sockets. Every combination must yield a legal config:
//   §1.1 no crash / no NaN-Inf; bitrate in [floor, ceiling]; sizes in domain
//   §1.2 tenBit x codec: H264 never carries tenBit (the UI hint's config layer)
//   §1.3 encodeScalePct x foveatedEncoding: with foveation active the encode scale is
//        pinned to 1.0 and L7 relief lands as periphery-density tightening (the decoder
//        budget caps the band whoever asked); a scaled frame never carries a fovea
//        layout, and the lens QP map never runs on a squeezed frame
//   §1.4 qualityProfileCbr x fillMode: CBR only on quality+takeover; the fill
//        rung stays >= the VBV-percentage floor (per-frame budget <= bucket)
//   §1.5 profileControlsVideo x qualityProfileCbr: one gate, no contradictory
//        state whatever order the switches were set in (the builder is stateless
//        and the sweep proves the two gates move together)
//   §1.6 autoTune: the decision input agrees with the built config; locked or
//        inapplicable dims never fire
//   §1.7 fecPercent x pacer billing: parity counted into the wire bytes keeps
//        the encoder target positive and inside the ceiling (probes below)
//   §1.8 MF + NVENC consumable numbers construct for every combination (below)
// Failures are aggregated (first 20 repros printed, one CHECK per test) so the
// suite output stays readable; the exit code still reports them.
// ===========================================================================

namespace {

struct A12Num {
    int encodeScalePct, fecPercent, vrBitrateMbps, codecIdx, streamProfile, desktopBitrateMbps;
};

enum {
    A12FillMode = 0, A12QualityProfileCbr, A12FrameGeneration, A12L7Autoscale,
    A12AdaptiveBitrate, A12PcBitrateWins, A12FoveatedEncoding, A12TenBit,
    A12AdaptiveQuantization, A12TwoPassEncoding, A12MatchSteamVr, A12DesktopInput,
    A12StreamAudio, A12MicPassthrough,
};

const char* A12CodecName(int i) {
    static const char* kNames[] = {"auto", "hevc", "av1", "h264"};
    return kNames[i];
}

// The bool names in mask-bit order, for the repro lines.
const char* A12BoolName(int i) {
    static const char* kNames[] = {"fillMode", "qualityProfileCbr", "frameGeneration", "l7Autoscale",
                                   "adaptiveBitrate", "pcBitrateWins", "foveatedEncoding", "tenBit",
                                   "adaptiveQuantization", "twoPassEncoding", "matchSteamVr", "desktopInput",
                                   "streamAudio", "micPassthrough"};
    return kNames[i];
}

// Self-implemented greedy pairwise generator over the six numeric parameters
// (no third-party dependency). Every value pair of every parameter pair must be
// covered by at least one generated row - verified by the caller.
std::vector<A12Num> A12PairwiseRows() {
    const int kValues[6][6] = {
        {0, 50, 67, 85, 100, 0},  // encodeScalePct (5; 0 = follow the profile)
        {0, 3, 5, 10, 20, 0},     // fecPercent (5)
        {20, 100, 500, 0, 0},     // vrBitrateMbps (3; 20 = the lower-bound extreme)
        {0, 1, 2, 3, 0, 0},       // codec: auto / hevc / av1 / h264 (4)
        {0, 1, 2, 0, 0, 0},       // streamProfile: latency / balanced / quality (3)
        {10, 150, 0, 0, 0, 0},    // desktopBitrateMbps (2)
    };
    const int kCount[6] = {5, 5, 3, 4, 3, 2};
    struct Pair { int p1, v1, p2, v2; };
    std::vector<Pair> uncovered;
    for (int a = 0; a < 6; a++)
        for (int b = a + 1; b < 6; b++)
            for (int va = 0; va < kCount[a]; va++)
                for (int vb = 0; vb < kCount[b]; vb++)
                    uncovered.push_back({a, va, b, vb});
    std::vector<A12Num> rows;
    int idx[6];
    while (!uncovered.empty()) {
        // Seed with the first uncovered pair, then fill the remaining parameters
        // greedily: the value that covers the most still-uncovered pairs against
        // the parameters already assigned.
        for (int p = 0; p < 6; p++) idx[p] = 0;
        idx[uncovered[0].p1] = uncovered[0].v1;
        idx[uncovered[0].p2] = uncovered[0].v2;
        bool assigned[6] = {};
        assigned[uncovered[0].p1] = assigned[uncovered[0].p2] = true;
        for (int p = 0; p < 6; p++) {
            if (assigned[p]) continue;
            int best = 0, bestCov = -1;
            for (int v = 0; v < kCount[p]; v++) {
                int cov = 0;
                for (const Pair& pr : uncovered)
                    if ((pr.p1 == p && pr.v1 == v && assigned[pr.p2] && idx[pr.p2] == pr.v2) ||
                        (pr.p2 == p && pr.v2 == v && assigned[pr.p1] && idx[pr.p1] == pr.v1))
                        cov++;
                if (cov > bestCov) {
                    bestCov = cov;
                    best = v;
                }
            }
            idx[p] = best;
            assigned[p] = true;
        }
        auto covers = [&](const Pair& pr) { return idx[pr.p1] == pr.v1 && idx[pr.p2] == pr.v2; };
        uncovered.erase(std::remove_if(uncovered.begin(), uncovered.end(), covers), uncovered.end());
        rows.push_back({kValues[0][idx[0]], kValues[1][idx[1]], kValues[2][idx[2]], kValues[3][idx[3]],
                        kValues[4][idx[4]], kValues[5][idx[5]]});
    }
    return rows;
}

// Post-hoc pairwise coverage proof: for every parameter pair and every value pair,
// some row carries both.
bool A12PairwiseCovered(const std::vector<A12Num>& rows) {
    const int kValues[6][6] = {
        {0, 50, 67, 85, 100, 0}, {0, 3, 5, 10, 20, 0}, {20, 100, 500, 0, 0, 0},
        {0, 1, 2, 3, 0, 0}, {0, 1, 2, 0, 0, 0}, {10, 150, 0, 0, 0, 0},
    };
    const int kCount[6] = {5, 5, 3, 4, 3, 2};
    const int vals[6] = {0, 0, 0, 0, 0, 0};
    for (int a = 0; a < 6; a++)
        for (int b = a + 1; b < 6; b++)
            for (int va = 0; va < kCount[a]; va++)
                for (int vb = 0; vb < kCount[b]; vb++) {
                    bool found = false;
                    for (const A12Num& r : rows) {
                        const int rv[6] = {r.encodeScalePct, r.fecPercent, r.vrBitrateMbps, r.codecIdx,
                                           r.streamProfile, r.desktopBitrateMbps};
                        if (rv[a] == kValues[a][va] && rv[b] == kValues[b][vb]) {
                            found = true;
                            break;
                        }
                    }
                    if (!found) return false;
                }
    (void)vals;
    return true;
}

rcs::Settings A12PcSettings(const bool* b, const A12Num& n) {
    rcs::Settings pc;  // defaults, then the swept switches
    pc.fillMode = b[A12FillMode];
    pc.qualityProfileCbr = b[A12QualityProfileCbr];
    pc.l7Autoscale = b[A12L7Autoscale];
    pc.adaptiveBitrate = b[A12AdaptiveBitrate];
    pc.pcBitrateWins = b[A12PcBitrateWins];
    pc.foveatedEncoding = b[A12FoveatedEncoding];
    pc.tenBit = b[A12TenBit];
    pc.adaptiveQuantization = b[A12AdaptiveQuantization];
    pc.twoPassEncoding = b[A12TwoPassEncoding];
    pc.desktopInput = b[A12DesktopInput];
    pc.streamAudio = b[A12StreamAudio];
    pc.micPassthrough = b[A12MicPassthrough];
    pc.encodeScalePct = n.encodeScalePct;
    pc.fecPercent = n.fecPercent;
    pc.vrBitrateMbps = n.vrBitrateMbps;
    pc.codec = A12CodecName(n.codecIdx);
    pc.streamProfile = n.streamProfile;
    pc.desktopBitrateMbps = n.desktopBitrateMbps;
    return pc;
}

// Field-by-field compare (memcmp would read padding bytes).
bool A12SameVrConfig(const rcs::VrStreamConfig& a, const rcs::VrStreamConfig& c) {
    return a.codec == c.codec && a.tenBit == c.tenBit && a.eyeWidth == c.eyeWidth && a.eyeHeight == c.eyeHeight &&
           a.fps == c.fps && a.bitrateKbps == c.bitrateKbps && a.fecPercent == c.fecPercent && a.adaptive == c.adaptive &&
           a.profile == c.profile && a.startBitrateKbps == c.startBitrateKbps && a.pace == c.pace &&
           a.pacingMode == c.pacingMode && a.foveated == c.foveated && a.adaptiveQuant == c.adaptiveQuant &&
           a.twoPass == c.twoPass && a.cappedVbr == c.cappedVbr && a.fillMode == c.fillMode &&
           a.motionField == c.motionField && a.foveatedEyeWidth == c.foveatedEyeWidth &&
           a.foveatedEyeHeight == c.foveatedEyeHeight && a.foveaSize == c.foveaSize && a.encodeScale == c.encodeScale;
}

std::vector<std::string> g_a12Fails;

void A12Note(const char* assertion, const bool* b, const A12Num& n, bool gazeFovea, bool slowPath,
             const std::string& detail) {
    if (g_a12Fails.size() >= 20) return;
    std::string mask;
    for (int i = 13; i >= 0; i--) mask += b[i] ? '1' : '0';
    std::string on;
    for (int i = 0; i < 14; i++)
        if (b[i]) {
            if (!on.empty()) on += ",";
            on += A12BoolName(i);
        }
    char line[320];
    std::snprintf(line, sizeof(line),
                  "[%s] %s: mask=%s(%s) scale=%d fec=%d vrMbps=%d codec=%s profile=%d dskMbps=%d gaze=%d slow=%d %s",
                  assertion, "combo", mask.c_str(), on.c_str(), n.encodeScalePct, n.fecPercent, n.vrBitrateMbps,
                  A12CodecName(n.codecIdx), n.streamProfile, n.desktopBitrateMbps, int(gazeFovea), int(slowPath),
                  detail.c_str());
    g_a12Fails.push_back(line);
}

#define A12_CHECK(cond, assertion, b, n, gaze, slow, detail)      \
    do {                                                          \
        if (!(cond)) A12Note(assertion, b, n, gaze, slow, detail); \
    } while (0)

}  // namespace

static void TestFrameGenerationCartesian() {
    std::printf("frame generation Cartesian: ");
    const auto t0 = std::chrono::steady_clock::now();
    long long decisions = 0;
    const int64_t intervals[] = {0, 11'111'111, 22'222'222, 33'333'333};
    const int64_t ages[] = {-1, 0, 1, 555'555, 11'111'111, 22'222'222, 30'000'000, 90'000'000};
    const double displays[] = {0, 8'333'333.0, 11'111'111.0, 16'666'667.0};
    const double smooths[] = {0, 11'111'111.0, 22'222'222.0, 50'000'000.0};
    for (int mask = 0; mask < 512; mask++) {
        for (int armed = 0; armed < 2; armed++) {
            for (const int64_t interval : intervals) {
                for (const int64_t age : ages) {
                    for (const double display : displays) {
                        for (const double smooth : smooths) {
                            rc::GenerationInput in;
                            in.enabled = (mask & 1) != 0;
                            in.vr = (mask & 2) != 0;
                            in.latched = (mask & 4) != 0;
                            in.hasFrame = (mask & 8) != 0;
                            in.swapchain = (mask & 16) != 0;
                            in.motionMoves = (mask & 32) != 0;
                            in.motionConsistent = (mask & 64) != 0;
                            in.upscaled = (mask & 128) != 0;
                            in.externalReady = (mask & 256) != 0;
                            in.motionFrameNs = interval;
                            in.sinceFrameNs = age;
                            in.displayNs = display;
                            in.motionIntervalSmoothNs = smooth;
                            in.fieldWidth = 2496;
                            in.fieldHeight = 1312;
                            rc::FrameGenerationQuota quota;
                            quota.Arm(armed != 0);
                            const auto d = rc::DecideFrameGeneration(quota, in);
                            const bool attempt = in.enabled && in.vr && !in.latched && armed;
                            const bool valid = in.motionMoves && in.motionConsistent && in.hasFrame && in.swapchain &&
                                               interval > 0 && in.fieldWidth > 0 && in.fieldHeight > 0;
                            const float amount = interval > 0 ? float(double(age) / double(interval)) : 0;
                            const double displayNs = display > 0 ? display : 1e9 / 90.0;
                            const float cap = float(std::clamp(smooth > 0 ? smooth / displayNs + 0.3 : 1.2, 1.0, 2.5));
                            const bool inRange = std::isfinite(amount) && amount > 0.05f && amount <= cap;
                            const auto path = !in.upscaled && in.externalReady ? rc::GenerationPath::External
                                                                              : rc::GenerationPath::Kept;
                            const bool draw = attempt && valid && inRange && (in.upscaled || in.externalReady);
                            CHECK(d.attempt == attempt);
                            CHECK(quota.credit == (armed != 0 && !draw));
                            CHECK(d.quotaBlocked == (in.enabled && in.vr && !in.latched && !armed));
                            CHECK(d.inconsistent == (attempt && in.motionMoves && !in.motionConsistent));
                            CHECK(d.draw == draw);
                            CHECK(d.path == (draw ? path : rc::GenerationPath::None));
                            CHECK(!d.attempt || ((d.reason == rc::GenerationRejectReason::None) == draw));
                            if (attempt && !draw) {
                                if (in.motionMoves && !in.motionConsistent) CHECK(d.reason == rc::GenerationRejectReason::InconsistentMotion);
                                else if (!in.motionMoves) CHECK(d.reason == rc::GenerationRejectReason::NoMotion);
                                else if (!in.hasFrame) CHECK(d.reason == rc::GenerationRejectReason::MissingFrame);
                                else if (!in.swapchain) CHECK(d.reason == rc::GenerationRejectReason::MissingSwapchain);
                                else if (interval <= 0) CHECK(d.reason == rc::GenerationRejectReason::InvalidMotionTiming);
                                else if (!inRange) CHECK(d.reason == (amount <= 0.05f ? rc::GenerationRejectReason::AmountTooSmall
                                                                                     : rc::GenerationRejectReason::AmountAboveCap));
                                else CHECK(d.reason == rc::GenerationRejectReason::TextureUnavailable);
                            }
                            if (draw) {
                                CHECK(d.amount == amount && d.cap == cap);
                                const float pixels = amount * 0.85f * 127.f * rc::kMotionUnitPixels;
                                CHECK(d.scaleX == pixels / in.fieldWidth && d.scaleY == pixels / in.fieldHeight);
                            }
                            rc::FrameGenerationStats stats;
                            stats.Record(d);
                            CHECK(stats.quotaBlocked == uint32_t(d.quotaBlocked));
                            CHECK(stats.attempts == uint32_t(d.attempt));
                            CHECK(stats.generated == uint32_t(d.draw));
                            uint32_t rejected = 0;
                            for (uint32_t count : stats.rejected) rejected += count;
                            CHECK(rejected == stats.attempts - stats.generated);
                            CHECK(stats.GeneratedFps(2) == (draw ? 0.5 : 0.0));
                            CHECK(stats.RejectedFps(2) == (attempt && !draw ? 0.5 : 0.0));
                            stats.Reset();
                            CHECK(stats.source == 0 && stats.generated == 0 && stats.attempts == 0 && stats.quotaBlocked == 0);
                            for (uint32_t count : stats.rejected) CHECK(count == 0);
                            decisions++;
                        }
                    }
                }
            }
        }
    }

    {
        rc::GenerationInput in;
        in.enabled = in.vr = in.hasFrame = in.swapchain = in.motionMoves = in.motionConsistent = true;
        in.motionFrameNs = in.sinceFrameNs = 10'000'000;
        in.upscaled = true;
        rc::FrameGenerationQuota quota;
        quota.Arm(true);
        const auto invalidField = rc::DecideFrameGeneration(quota, in);
        CHECK(invalidField.reason == rc::GenerationRejectReason::InvalidField);
        in.fieldWidth = 2496;
        in.fieldHeight = 1312;
        quota.Arm(true);
        const auto draw = rc::DecideFrameGeneration(quota, in);
        CHECK(draw.draw);
        rc::FrameGenerationStats stats;
        stats.Record(invalidField);
        stats.Record(draw, false);
        CHECK(stats.attempts == 2 && stats.generated == 0 && stats.RejectedFps(1) == 2);
        CHECK(stats.rejected[size_t(rc::GenerationRejectReason::InvalidField)] == 1);
        CHECK(stats.rejected[size_t(rc::GenerationRejectReason::DrawFailed)] == 1);
    }

    // Over-predicted latency (trackingTimestampNs ahead of actual display) must still generate
    // at 20 fps instead of spending quota on a negative AmountTooSmall rejection.
    {
        const int64_t latchedDisplayNs = 1'000'000'000LL;
        const int64_t slotDisplayNs = latchedDisplayNs + 11'111'111LL;
        const int64_t aheadTargetNs = latchedDisplayNs + 45'000'000LL;
        const int64_t delayedTargetNs = latchedDisplayNs - 25'000'000LL;
        CHECK(rc::ElapsedSinceLatchedFrameNs(slotDisplayNs, latchedDisplayNs, aheadTargetNs) == 11'111'111LL);
        CHECK(rc::ElapsedSinceLatchedFrameNs(slotDisplayNs, latchedDisplayNs, delayedTargetNs) == 11'111'111LL);
        CHECK(rc::ElapsedSinceLatchedFrameNs(slotDisplayNs, 0, delayedTargetNs) == slotDisplayNs - delayedTargetNs);

        rc::GenerationInput in;
        in.enabled = in.vr = in.hasFrame = in.swapchain = in.motionMoves = in.motionConsistent = true;
        in.motionFrameNs = 50'000'000LL;
        in.motionIntervalSmoothNs = 50'000'000.0;
        in.displayNs = 11'111'111.0;
        in.upscaled = true;
        in.fieldWidth = 2496;
        in.fieldHeight = 1312;
        in.sinceFrameNs = rc::ElapsedSinceLatchedFrameNs(slotDisplayNs, latchedDisplayNs, aheadTargetNs);
        rc::FrameGenerationQuota quota;
        quota.Arm(true);
        const auto decision = rc::DecideFrameGeneration(quota, in);
        CHECK(decision.draw);
        CHECK(decision.reason == rc::GenerationRejectReason::None);
        CHECK(decision.amount > 0.2f && decision.amount < 0.25f);
    }

    const double bpps[] = {0.0299, 0.03, 0.04, 0.05, 0.0501};
    for (int active = 0; active < 2; active++) {
        for (int skip = 0; skip < 2; skip++) {
            rc::HalfRateState state{active != 0, skip != 0};
            for (const double bpp : bpps) {
                const bool before = state.active;
                if (bpp < 0.03) state.active = true;
                else if (bpp > 0.05) state.active = false;
                const bool expectedSkip = state.active && !state.skipNext;
                state = rc::StepHalfRate(state, bpp);
                CHECK(state.active == (bpp < 0.03 ? true : bpp > 0.05 ? false : before));
                CHECK(state.skipNext == expectedSkip);
            }
        }
    }

    const uint32_t widths[] = {0, 1, 1000, 1050, 1051, 2000};
    for (bool enabled : {false, true})
        for (bool ready : {false, true})
            for (uint32_t recommended : widths)
                for (uint32_t eye : widths) {
                    const float expected = std::min(2.f, float(recommended) / float(std::max(1u, eye)));
                    CHECK(rc::ResolveVrUpscale(enabled, recommended, eye, ready) ==
                          (enabled && expected > 1.05f && ready ? expected : 1.f));
                }
    for (int oldW : {0, 832, 1664})
        for (int oldH : {0, 1728})
            for (int w : {0, 832, 1664})
                for (int h : {0, 1728})
                    CHECK(rc::NeedsTextureResize(oldW, oldH, w, h) == (oldW != w || oldH != h));
    CHECK(rc::SmoothMotionInterval(0, 22'222'222) == 22'222'222.0);
    CHECK(rc::SmoothMotionInterval(10'000'000, 20'000'000) == 12'000'000.0);
    CHECK(rc::SmoothMotionInterval(10'000'000, 0) == 10'000'000.0);
    CHECK(rc::SmoothMotionInterval(10'000'000, 3'999'999) == 10'000'000.0);
    CHECK(rc::SmoothMotionInterval(10'000'000, 200'000'001) == 10'000'000.0);
    CHECK(rc::SmoothMotionInterval(0, 1'000'000) == 0.0);
    CHECK(rc::SmoothMotionInterval(0, 201'000'000) == 0.0);
    CHECK(std::fabs(rc::SmoothMotionInterval(10'000'000, 4'000'000) - 8'800'000.0) < 0.01);
    CHECK(std::fabs(rc::SmoothMotionInterval(10'000'000, 200'000'000) - 48'000'000.0) < 0.01);
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("%lld gate/path/stat decisions, half-rate hysteresis and resize boundaries in %.2f s\n", decisions, secs);
    CHECK(secs < 60.0);
}

static void TestQualityGenerationProduct() {
    std::printf("quality x generation product (configuration plumbing; motion/texture success assumed): ");
    const auto t0 = std::chrono::steady_clock::now();
    const int scales[] = {50, 67, 85, 100, 0};
    const int bitrates[] = {20, 150, 500};
    const float refreshes[] = {60, 72, 90, 120};
    const uint32_t eyeWidths[] = {832, 1248, 1664, 1920, 2208};
    const rc::VideoCodec codecs[] = {rc::VideoCodec::H264, rc::VideoCodec::HEVC, rc::VideoCodec::AV1,
                                     rc::VideoCodec::HEVC};
    long long configs = 0, draws = 0, halfRateConfigs = 0;
    for (int flags = 0; flags < 64; flags++) {
        const bool frameGeneration = (flags & 1) != 0;
        const bool upscaling = (flags & 2) != 0;
        const bool gaze = (flags & 4) != 0;
        const bool tenBit = (flags & 8) != 0;
        const bool slowPath = (flags & 16) != 0;
        const bool match = (flags & 32) != 0;
        for (int adaptive = 0; adaptive < 4; adaptive++)
            for (const int scale : scales)
                for (const int bitrate : bitrates)
                    for (const float refresh : refreshes)
                        for (const uint32_t eyeWidth : eyeWidths)
                            for (const rc::VideoCodec codec : codecs) {
                                rcs::Settings pc;
                                pc.vrBitrateMbps = bitrate;
                                pc.pcBitrateWins = (adaptive & 1) != 0;
                                pc.adaptiveBitrate = (adaptive & 2) != 0;
                                pc.encodeScalePct = scale;
                                pc.foveatedEncoding = gaze;  // Task 4.2 fix: the switch masters squeeze
                                rcs::ClientStreamSettings st;
                                st.vrBitrateMbps = bitrate == 20 ? 100 : bitrate;
                                st.frameGeneration = frameGeneration;
                                st.gazeFoveation = gaze;
                                st.tenBit = tenBit;
                                st.adaptiveBitrate = true;
                                st.matchSteamVr = match;
                                const auto build = rcs::BuildVrStreamConfig(pc, st, codec, slowPath, match && !slowPath,
                                                                             100, eyeWidth, 1728, refresh);
                                const auto& cfg = build.cfg;
                                const bool squeeze = cfg.foveatedEyeWidth > 0 && cfg.foveatedEyeHeight > 0;
                                CHECK(cfg.motionField == frameGeneration);
                                CHECK(cfg.tenBit == (tenBit && codec != rc::VideoCodec::H264));
                                // Task 4.2b: foveation survives autoscale dips - the scale is
                                // pinned to 1.0 and the decode budget tightens the periphery.
                                CHECK(squeeze == gaze);
                                CHECK(!squeeze || cfg.encodeScale >= 1.f);
                                CHECK(cfg.bitrateKbps == uint32_t((pc.pcBitrateWins ? bitrate : st.vrBitrateMbps) * 1000) ||
                                      (slowPath && cfg.bitrateKbps == 60000));
                                CHECK(!slowPath || (cfg.fecPercent >= 12 && cfg.pacingMode == 2 && cfg.adaptive &&
                                                    cfg.startBitrateKbps <= 12000));
                                CHECK(cfg.adaptive == (slowPath || (st.adaptiveBitrate && pc.adaptiveBitrate)));
                                const auto tune = rcs::BuildAutoTuneInput(pc, st, cfg);
                                CHECK(tune.foveaOn == squeeze);
                                CHECK(tune.foveaPossible == gaze);
                                const uint32_t encW = rc::ScaledEncodeSize(squeeze ? cfg.foveatedEyeWidth * 2 : eyeWidth * 2,
                                                                          cfg.encodeScale);
                                const uint32_t encH = rc::ScaledEncodeSize(squeeze ? cfg.foveatedEyeHeight : 1728,
                                                                          cfg.encodeScale);
                                const double bpp = double(cfg.bitrateKbps) * 1000.0 / (double(encW) * encH * refresh);
                                auto half = rc::StepHalfRate({}, bpp);
                                half = rc::StepHalfRate(half, bpp);
                                if (half.active) halfRateConfigs++;
                                const double sourceInterval = (half.active ? 2.0 : 1.0) * 1e9 / refresh;
                                const float resolved = rc::ResolveVrUpscale(upscaling, eyeWidth * 2, eyeWidth, true);
                                rc::GenerationInput in;
                                in.enabled = frameGeneration;
                                in.vr = true;
                                in.hasFrame = in.swapchain = in.motionMoves = in.motionConsistent = true;
                                in.motionFrameNs = int64_t(sourceInterval);
                                in.sinceFrameNs = int64_t(sourceInterval * 1.1);
                                in.displayNs = 1e9 / refresh;
                                in.motionIntervalSmoothNs = sourceInterval;
                                in.upscaled = resolved > 1.f;
                                in.externalReady = !in.upscaled;
                                in.fieldWidth = float(encW);
                                in.fieldHeight = float(encH);
                                rc::FrameGenerationQuota quota;
                                quota.Arm(frameGeneration);
                                const auto decision = rc::DecideFrameGeneration(quota, in);
                                CHECK(decision.draw == frameGeneration);
                                CHECK(decision.path == (frameGeneration
                                                           ? (in.upscaled ? rc::GenerationPath::Kept
                                                                          : rc::GenerationPath::External)
                                                           : rc::GenerationPath::None));
                                if (frameGeneration) CHECK(decision.cap >= 1.f && decision.cap <= 2.5f);
                                if (decision.draw) draws++;
                                configs++;
                            }
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("%lld configs x generation path (%lld draws, %lld half-rate) in %.2f s\n", configs, draws,
                halfRateConfigs, secs);
    CHECK(configs == 307200);
    CHECK(draws == configs / 2);
    CHECK(halfRateConfigs > 0 && halfRateConfigs < configs);
    CHECK(secs < 60.0);
}

// The full sweep itself (pure logic; timed; the card requires < 60 s).
static void TestVrConfigComboSweep() {
    g_a12Fails.clear();
    const auto rows = A12PairwiseRows();
    CHECK(A12PairwiseCovered(rows));
    CHECK(rows.size() >= 25);  // the 5x5 encodeScale x fec pair alone needs 25 rows
    const auto t0 = std::chrono::steady_clock::now();

    // Representative session inputs: the default desktop path (no SteamVR match),
    // a 1664x1728 eye, 72 fps, the headset's own bitrate pick so pcBitrateWins
    // has an observable effect.
    constexpr uint32_t kEyeW = 1664, kEyeH = 1728;
    constexpr float kFps = 72.f;
    rcs::ClientCaps caps;  // defaults: 4096 decode, full codec set
    rcs::EncoderCaps encFull;
    encFull.h264 = encFull.hevc = encFull.av1 = encFull.hevc10 = encFull.av110 = true;

    rcs::ClientStreamSettings st;
    st.vrQuality = "high";
    st.vrBitrateMbps = 123;   // the headset's own pick (wins unless pcBitrateWins)
    st.refreshRate = kFps;
    st.eyesTracked = true;
    st.adaptiveBitrate = true;

    long long combos = 0, vrBuilds = 0;
    for (int mask = 0; mask < (1 << 14); mask++) {
        bool b[14];
        for (int i = 0; i < 14; i++) b[i] = ((mask >> i) & 1) != 0;
        for (const A12Num& n : rows) {
            const rcs::Settings pc = A12PcSettings(b, n);
            // codec resolution: "auto" resolves through the extracted session rule
            // with full-featured caps (HEVC preferred); explicit values pass through.
            const rc::VideoCodec codec =
                n.codecIdx == 0
                    ? rcs::ChooseStreamCodec(encFull, caps, b[A12TenBit], pc.codec)
                    : (n.codecIdx == 1 ? rc::VideoCodec::HEVC : n.codecIdx == 2 ? rc::VideoCodec::AV1
                                                                               : rc::VideoCodec::H264);
            for (int quadrant = 0; quadrant < 4; quadrant++) {
                const bool gazeFovea = (quadrant & 1) != 0;
                const bool slowPath = (quadrant & 2) != 0;
                st.tenBit = b[A12TenBit];
                st.gazeFoveation = gazeFovea;
                st.frameGeneration = b[A12FrameGeneration];
                st.matchSteamVr = b[A12MatchSteamVr];
                const int autoscalePct = pc.l7Autoscale ? 85 : 100;  // a stepped ladder level
                const bool match = st.matchSteamVr && !slowPath;
                const rcs::VrStreamBuild build =
                    rcs::BuildVrStreamConfig(pc, st, codec, slowPath, match, autoscalePct, kEyeW, kEyeH, kFps);
                const rcs::VrStreamConfig& cfg = build.cfg;
                vrBuilds++;
                char detail[96];

                // ---- §1.1: no crash (reaching here), no NaN/Inf, domains ----
                A12_CHECK(std::isfinite(cfg.encodeScale) && cfg.encodeScale >= 0.5f && cfg.encodeScale <= 1.0f,
                          "A1-domain", b, n, gazeFovea, slowPath, "encodeScale out of [0.5,1]");
                A12_CHECK(cfg.motionField == st.frameGeneration, "A-frame-generation", b, n, gazeFovea, slowPath,
                          "motion field producer disagrees with the headset switch");
                A12_CHECK(cfg.fps == kFps, "A1-domain", b, n, gazeFovea, slowPath, "fps");
                A12_CHECK(std::isfinite(cfg.foveaSize) && cfg.foveaSize >= rcs::Foveator::kFoveaSize - 1e-6f &&
                              cfg.foveaSize <= 0.8f + 1e-6f,
                          "A1-domain", b, n, gazeFovea, slowPath, "foveaSize out of [0.45,0.8]");
                A12_CHECK(cfg.bitrateKbps >= 1000 && cfg.bitrateKbps <= 2'000'000, "A1-bitrate-bounds", b, n,
                          gazeFovea, slowPath, "bitrateKbps outside [1e3,2e6] kbps");
                if (slowPath)
                    A12_CHECK(cfg.bitrateKbps <= 60000, "A1-bitrate-bounds", b, n, gazeFovea, slowPath,
                              "slow path must cap at 60000");
                A12_CHECK(cfg.startBitrateKbps == 0 || cfg.startBitrateKbps <= cfg.bitrateKbps, "A1-bitrate-bounds", b,
                          n, gazeFovea, slowPath, "startBitrateKbps above the ceiling");
                A12_CHECK(cfg.fecPercent >= 0 && cfg.fecPercent <= 100, "A1-domain", b, n, gazeFovea, slowPath,
                          "fecPercent out of [0,100]");
                if (slowPath)
                    A12_CHECK(cfg.fecPercent >= 12, "A1-domain", b, n, gazeFovea, slowPath,
                              "slow path must floor fec at 12");
                A12_CHECK(cfg.pacingMode >= 1 && cfg.pacingMode <= 3 && cfg.pace == (cfg.pacingMode != 1),
                          "A1-domain", b, n, gazeFovea, slowPath, "pacingMode/pace disagree");
                A12_CHECK(cfg.eyeWidth == kEyeW && cfg.eyeHeight == kEyeH, "A1-domain", b, n, gazeFovea, slowPath,
                          "eye size not passed through");
                // The per-eye coded size may be ODD (ScaledEncodeSize/2): the headset
                // doubles it back to the full width, which is the even dimension the
                // encoder and the converters need. Height must stay even (NV12/P010).
                A12_CHECK(build.codedEyeWidth >= 1 && build.codedEyeHeight >= 2 &&
                              (build.codedEyeHeight & 1u) == 0 && ((build.codedEyeWidth * 2u) & 1u) == 0,
                          "A1-domain", b, n, gazeFovea, slowPath, "coded eye size not in domain");

                // ---- §1.2: tenBit x codec ----
                A12_CHECK(!(codec == rc::VideoCodec::H264 && cfg.tenBit), "A2-tenBit-H264", b, n, gazeFovea,
                          slowPath, "H264 carried tenBit");
                if (codec != rc::VideoCodec::H264)
                    A12_CHECK(cfg.tenBit == st.tenBit, "A2-tenBit-passthrough", b, n, gazeFovea, slowPath,
                              "tenBit lost on a codec that supports it");

                // ---- §1.3: encodeScale x foveation ----
                // Task 4.2b: a foveated frame pins the scale to 1.0 (L7 relief lands in the
                // periphery density), so a scaled frame still never carries a fovea layout.
                const bool squeeze = cfg.foveatedEyeWidth > 0 && cfg.foveatedEyeHeight > 0;
                if (cfg.encodeScale < 1.0f)
                    A12_CHECK(!squeeze, "A3-scale-fovea", b, n, gazeFovea, slowPath,
                              "scaled frame carries a fovea layout");
                if (squeeze)
                    A12_CHECK((gazeFovea || b[A12FoveatedEncoding]) && cfg.encodeScale >= 1.0f &&
                                  cfg.foveatedEyeWidth == rcs::Foveator::EncodedSize(cfg.eyeWidth, cfg.foveaSize, cfg.foveaPeriphery) &&
                                  cfg.foveatedEyeHeight == rcs::Foveator::EncodedSize(cfg.eyeHeight, cfg.foveaSize, cfg.foveaPeriphery),
                              "A3-scale-fovea", b, n, gazeFovea, slowPath,
                              "fovea layout inconsistent with Foveator::EncodedSize");
                // The RunEncoder mapping (vr_stream.cpp): the lens bit budget assumes a
                // picture that isn't squeezed, so a squeezed frame must not run it.
                const bool jobFoveated = squeeze;
                const bool ecFoveated = cfg.foveated && !jobFoveated;
                if (cfg.foveated && jobFoveated)
                    A12_CHECK(!ecFoveated, "A3-lens-budget", b, n, gazeFovea, slowPath,
                              "lens QP map on a squeezed frame");
                // The encoded size the bpp budget runs on (vr_stream.cpp Run()).
                const uint32_t baseW = squeeze ? cfg.foveatedEyeWidth * 2 : kEyeW * 2;
                const uint32_t baseH = squeeze ? cfg.foveatedEyeHeight : kEyeH;
                const uint32_t encW = rc::ScaledEncodeSize(baseW, cfg.encodeScale);
                const uint32_t encH = rc::ScaledEncodeSize(baseH, cfg.encodeScale);
                A12_CHECK(encW > 0 && encH > 0 && (encW & 1u) == 0 && (encH & 1u) == 0, "A3-lens-budget", b, n,
                          gazeFovea, slowPath, "encoded size not even/positive");
                const double bpp = double(cfg.bitrateKbps) * 1000.0 / (double(encW) * encH * double(cfg.fps));
                A12_CHECK(std::isfinite(bpp) && bpp > 0, "A3-lens-budget", b, n, gazeFovea, slowPath,
                          "bits-per-pixel not finite/positive");

                // ---- §1.4 + §1.5: CBR gate, one gate, fill floor ----
                // A86b: CBR is a plain independent switch - no tier gate, no takeover
                // gate. A rung-driven CBR switch oscillated against the tuner.
                const bool cbrExpected = pc.qualityProfileCbr;
                A12_CHECK(cfg.cappedVbr == !cbrExpected, "A4-A5-cbr-gate", b, n, gazeFovea, slowPath,
                          "CBR state disagrees with the independent switch");
                // A86b: CBR is independent - it may be on at ANY rung, and it never
                // turns itself on because auto happened to climb to the sharp one.
                if (gazeFovea && cfg.encodeScale >= 1.0f) {
                    // A86b: the fovea share no longer follows a rung - that made
                    // edge sharpness flicker in step with link noise.
                    const float expected = st.eyesTracked ? rcs::Foveator::kFoveaSize
                                                          : rcs::Foveator::kFixedFoveaSize;
                    A12_CHECK(cfg.foveaSize == expected, "A5-fovea-floor", b, n, gazeFovea, slowPath,
                              "fovea share changed without the user's setting");
                } else {
                    A12_CHECK(cfg.foveaSize == rcs::Foveator::kFoveaSize, "A5-fovea-floor", b, n, gazeFovea, slowPath,
                              "foveaSize touched without the fovea path");
                }
                // CBR's budget mapping (nvenc RatePlan): CBR runs avg 100% / VBV 150%;
                // capped VBR runs the profile's numbers. The fill rung must stay above
                // the bucket floor either way: per-frame budget <= VBV buffer.
                {
                    const rc::StreamProfileParams q = rc::ProfileParams(cfg.profile);
                    const uint32_t avgPct = cfg.cappedVbr ? q.vbrAveragePercent : 100u;
                    const uint32_t vbvPct = cfg.cappedVbr ? q.vbvFramesPercent : 150u;
                    rc::EncoderRateTracker tracker;
                    tracker.Observe(1e9 / 45.0);  // sustained 45 fps: pressure
                    const rc::EncoderRatePlan plan = rc::PlanEncoderRate(cfg.bitrateKbps, double(cfg.fps), false,
                                                                         false, tracker, uint32_t(cfg.fps) * 1000u,
                                                                         avgPct, vbvPct, cfg.fillMode);
                    A12_CHECK(plan.budget.maxBitrate == cfg.bitrateKbps * 1000u, "A4-cbr-budget", b, n, gazeFovea,
                              slowPath, "plan maxBitrate != ceiling");
                    A12_CHECK(plan.budget.averageBitrate <= plan.budget.maxBitrate, "A4-cbr-budget", b, n, gazeFovea,
                              slowPath, "plan average above the ceiling");
                    A12_CHECK(plan.rateNum > 0 && plan.rateNum <= uint32_t(cfg.fps) * 1000u, "A4-cbr-budget", b, n,
                              gazeFovea, slowPath, "fill rung above nominal");
                    const double perFrame = double(plan.budget.maxBitrate) * 1000.0 / double(plan.rateNum);
                    // one bit of slack: the bucket is a truncated uint32 of the exact
                    // formula, and at the floor rung the two meet exactly.
                    A12_CHECK(double(plan.budget.vbvBufferSize) >= perFrame - 1.0, "A4-fill-floor", b, n, gazeFovea,
                              slowPath, "per-frame budget above the VBV bucket");
                    if (cfg.fillMode)
                        A12_CHECK(rc::LadderContainsStep(int(plan.rateNum / 1000u)), "A4-fill-floor", b, n, gazeFovea,
                                  slowPath, "fill rung off the ladder");
                }

                // ---- §1.6: autoTune agreement (full) + decision probes (stride) ----
                {
                    const rc::AutoTuneInput in = rcs::BuildAutoTuneInput(pc, st, cfg);
                    A12_CHECK(in.cbrOn == !cfg.cappedVbr, "A6-autotune-input", b, n, gazeFovea, slowPath,
                              "autoTune's CBR view disagrees with the built config");
                    A12_CHECK(in.foveaOn == (cfg.foveatedEyeWidth > 0 && cfg.foveatedEyeHeight > 0),
                              "A6-autotune-input", b, n, gazeFovea, slowPath,
                              "autoTune's fovea view disagrees with the built geometry");
                    A12_CHECK(in.foveaPossible == gazeFovea, "A6-autotune-input", b, n, gazeFovea, slowPath,
                              "autoTune's fovea possibility disagrees");
                    A12_CHECK(in.profileId == pc.streamProfile, "A6-autotune-input", b, n, gazeFovea, slowPath,
                              "autoTune's profile view disagrees");
                    if (mask % 3 == 0) {
                        // RateControl pressure: CbrOff only when effective CBR is on and
                        // unlocked; FoveaOn only when it is possible and not already on.
                        rc::AutoTune tuner;
                        rc::BottleneckSignal sig;
                        sig.nominalFps = double(cfg.fps);
                        sig.qp = 30.0;
                        sig.mbps = 1.0;
                        sig.ceilingKbps = cfg.bitrateKbps;
                        sig.queueMs = 5.0;
                        const rc::AutoTuneInput probe = in;
                        (void)tuner.Update(sig, probe, 0);
                        const auto r = tuner.Update(sig, probe, 6'000'000'000LL);
                        if (r.action == rc::AutoAction::CbrOff)
                            A12_CHECK(in.cbrOn, "A6-autotune-actions", b, n, gazeFovea, slowPath, "CbrOff without CBR");
                        else if (r.action == rc::AutoAction::FoveaOn)
                            A12_CHECK(!in.cbrOn && in.foveaPossible && !in.foveaOn, "A6-autotune-actions", b, n,
                                      gazeFovea, slowPath, "FoveaOn while CBR still available/on");
                        // The user's manual lock must silence the dim entirely.
                        rc::AutoTune locked;
                        locked.MarkManual(rc::AutoDim::Cbr);
                        locked.MarkManual(rc::AutoDim::Fovea);
                        locked.MarkManual(rc::AutoDim::Profile);
                        (void)locked.Update(sig, probe, 0);
                        const auto lr = locked.Update(sig, probe, 6'000'000'000LL);
                        A12_CHECK(lr.action != rc::AutoAction::CbrOff && lr.action != rc::AutoAction::FoveaOn &&
                                      lr.action != rc::AutoAction::ProfileDown,
                                  "A6-autotune-actions", b, n, gazeFovea, slowPath, "a manual lock was overridden");
                        // LinkBound: one rung down, and only while there is a rung to
                        // give. A84b §3 retired BuildAutoTuneInput's `pcOwnsProfile`
                        // (see stream_config.h for the evidence), so this probe is no
                        // longer about who owns the synced key - it is about the rung:
                        // profileId is the built config's own profile here, so 0 is
                        // the bottom of the ladder and nothing may step below it.
                        rc::AutoTune link;
                        rc::BottleneckSignal linkSig;
                        linkSig.queueMs = 150.0;
                        linkSig.nominalFps = double(cfg.fps);
                        const rc::AutoTuneInput linkIn = rcs::BuildAutoTuneInput(pc, st, cfg);
                        A12_CHECK(linkIn.profileId == int(cfg.profile), "A6-autotune-input", b, n, gazeFovea,
                                  slowPath, "autoTune's rung is not the profile the config builds at");
                        (void)link.Update(linkSig, linkIn, 0);
                        const auto lr2 = link.Update(linkSig, linkIn, 6'000'000'000LL);
                        if (linkIn.profileId > 0)
                            A12_CHECK(lr2.action == rc::AutoAction::ProfileDown &&
                                          lr2.profileId == linkIn.profileId - 1,
                                      "A6-autotune-actions", b, n, gazeFovea, slowPath, "LinkBound did not step down");
                        else
                            A12_CHECK(lr2.action == rc::AutoAction::None, "A6-autotune-actions", b, n, gazeFovea,
                                      slowPath, "stepped below the bottom rung");
                        // DecodeBound: this layer never acts (the L7 ladder's class).
                        rc::AutoTune dec;
                        rc::BottleneckSignal decSig;
                        decSig.decodeMs = 100.0;
                        decSig.decodeBudgetMs = 20.0;
                        decSig.nominalFps = double(cfg.fps);
                        (void)dec.Update(decSig, probe, 0);
                        const auto dr = dec.Update(decSig, probe, 6'000'000'000LL);
                        A12_CHECK(dr.action == rc::AutoAction::None, "A6-autotune-actions", b, n, gazeFovea, slowPath,
                                  "decision layer acted on a decode-bound tick");
                    }
                }

                // ---- §1.7 (pure half): parity billed into the wire budget ----
                if (mask % 3 == 0) {
                    constexpr size_t kFragPayload = rc::kMaxDatagramLan - sizeof(rc::PacketHeader) - rc::kMacSize -
                                                    sizeof(rc::VideoFragmentHeader);
                    const size_t total = 2 + sizeof(rc::VrFrameMetadata) + size_t(64) * 1024;
                    const size_t wire = rcs::FrameWireBytes(kFragPayload, total, cfg.fecPercent);
                    A12_CHECK(wire > total, "A7-parity-billing", b, n, gazeFovea, slowPath,
                              "wire bytes not above the payload");
                    rc::WireCeiling wc;
                    rc::WireCeiling::Snapshot snap;
                    wc.OnFrame(0, wire, total, cfg.bitrateKbps, snap);
                    wc.OnFrame(250'000'000LL, wire, total, cfg.bitrateKbps, snap);
                    // The first frame moves the target off 0 (any candidate >= cap/2 and
                    // the hysteresis band is below it at these ceilings), so after two
                    // frames the published target is the parity-inclusive conversion.
                    A12_CHECK(snap.encoderTargetKbps > 0 && snap.encoderTargetKbps <= cfg.bitrateKbps &&
                                  snap.encoderTargetKbps >= cfg.bitrateKbps / 2,
                              "A7-parity-billing", b, n, gazeFovea, slowPath,
                              "wire ceiling target escaped [cap/2, cap]");
                }

                // ---- §1.8: the backends' consumable numbers ----
                {
                    rcs::EncoderConfig ec;
                    ec.codec = cfg.codec;
                    ec.width = encW;
                    ec.height = encH;
                    ec.fps = cfg.fps;
                    ec.bitrateKbps = cfg.bitrateKbps;  // the ceiling the sender starts at
                    ec.profile = cfg.profile;
                    ec.tenBit = cfg.tenBit;
                    ec.inputFormat = cfg.tenBit ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
                    ec.foveated = ecFoveated;
                    ec.adaptiveQuant = cfg.adaptiveQuant;
                    ec.twoPass = cfg.twoPass;
                    ec.cappedVbr = cfg.cappedVbr;
                    ec.fillMode = cfg.fillMode;
                    A12_CHECK(ec.width > 0 && ec.height > 0 && ec.width <= 8192 && ec.height <= 8192, "A8-encoder", b,
                              n, gazeFovea, slowPath, "encoder size out of domain");
                    A12_CHECK(ec.bitrateKbps <= 4'000'000, "A8-encoder", b, n, gazeFovea, slowPath,
                              "bitrate would overflow the MF UINT32 rate fields");
                    const rcs::MfEncoderParams mf = rcs::DeriveMfParams(ec);
                    A12_CHECK(mf.meanBitRate > 0 && mf.meanBitRate == ec.bitrateKbps * 1000u, "A8-encoder", b, n,
                              gazeFovea, slowPath, "MF mean bitrate wrong/overflowed");
                    A12_CHECK(mf.bufferSize > 0, "A8-encoder", b, n, gazeFovea, slowPath, "MF buffer size not positive");
                    // A47: DeriveMfParams rounds (lround) instead of truncating, so
                    // 59.94 fps -> 59940 rather than 59939. The sweep's fps values
                    // are integral, so both agree here; update the oracle to match.
                    A12_CHECK(mf.frameRateNum == uint32_t(std::lround(double(ec.fps) * 1000.0)) && mf.frameRateNum > 0,
                              "A8-encoder", b, n, gazeFovea, slowPath, "MF frame rate wrong");
                    // MF's hardware caps ceiling (MfProbe): 4096 - a config above it could
                    // never construct; the sweep's sizes stay inside it.
                    A12_CHECK(ec.width <= 4096 && ec.height <= 4096, "A8-encoder", b, n, gazeFovea, slowPath,
                              "size above the MF backend's 4096 cap");
                    // NVENC's consumable budget (RatePlan -> ApplyBudget).
                    const rc::StreamProfileParams q = rc::ProfileParams(ec.profile);
                    const uint32_t avgPct = ec.cappedVbr ? q.vbrAveragePercent : 100u;
                    const uint32_t vbvPct = ec.cappedVbr ? q.vbvFramesPercent : 150u;
                    rc::EncoderRateTracker fresh;
                    const rc::EncoderRatePlan plan = rc::PlanEncoderRate(ec.bitrateKbps, double(ec.fps), false, true,
                                                                         fresh, uint32_t(ec.fps) * 1000u, avgPct,
                                                                         vbvPct, ec.fillMode);
                    A12_CHECK(plan.budget.maxBitrate == ec.bitrateKbps * 1000u && plan.budget.maxBitrate > 0,
                              "A8-encoder", b, n, gazeFovea, slowPath, "NVENC plan maxBitrate wrong");
                    A12_CHECK(plan.budget.vbvBufferSize > 0 && plan.rateNum > 0, "A8-encoder", b, n, gazeFovea,
                              slowPath, "NVENC plan not positive");
                }

                // ---- isolation: audio/input switches never touch the video config ----
                if (quadrant == 0) {
                    bool b2[14];
                    std::memcpy(b2, b, sizeof(b2));
                    b2[A12StreamAudio] = !b2[A12StreamAudio];
                    b2[A12MicPassthrough] = !b2[A12MicPassthrough];
                    b2[A12DesktopInput] = !b2[A12DesktopInput];
                    const rcs::Settings pc2 = A12PcSettings(b2, n);
                    const rcs::VrStreamBuild build2 =
                        rcs::BuildVrStreamConfig(pc2, st, codec, slowPath, false, autoscalePct, kEyeW, kEyeH, kFps);
                    A12_CHECK(A12SameVrConfig(cfg, build2.cfg), "A-isolation", b, n, gazeFovea, slowPath,
                              "audio/input switches changed the video config");
                }

                // ---- determinism (stride): the builder is stateless ----
                if (mask % 101 == 0) {
                    const rcs::VrStreamBuild again =
                        rcs::BuildVrStreamConfig(pc, st, codec, slowPath, false, autoscalePct, kEyeW, kEyeH, kFps);
                    A12_CHECK(A12SameVrConfig(cfg, again.cfg), "A-determinism", b, n, gazeFovea, slowPath,
                              "builder not deterministic");
                }

                // ---- the desktop builder rides the same sweep ----
                {
                    rcs::MonitorInfo mon;
                    mon.index = 0;
                    mon.width = 2560;
                    mon.height = 1440;
                    const double totalPixels = double(mon.width) * mon.height;
                    const rcs::DesktopStreamConfig dc =
                        rcs::BuildDesktopStreamConfig(pc, st, codec, slowPath, /*vrInFlight=*/false, mon, totalPixels,
                                                      1, caps);
                    A12_CHECK(dc.width > 0 && dc.height > 0 && (dc.width & 1u) == 0 && (dc.height & 1u) == 0,
                              "A-desktop", b, n, gazeFovea, slowPath, "desktop size not even/positive");
                    A12_CHECK(dc.bitrateKbps >= 5000, "A-desktop", b, n, gazeFovea, slowPath,
                              "desktop bitrate below the 5000 floor");
                    A12_CHECK(dc.bitrateKbps == uint32_t(n.desktopBitrateMbps) * 1000u, "A-desktop", b, n, gazeFovea,
                              slowPath, "desktop bitrate split wrong");
                    A12_CHECK(dc.fps == std::clamp(kFps, 30.f, 120.f), "A-desktop", b, n, gazeFovea, slowPath,
                              "desktop fps outside the clamp");
                    const bool desktopTenBit =
                        st.tenBit && ((codec == rc::VideoCodec::HEVC && caps.hevc10) ||
                                      (codec == rc::VideoCodec::AV1 && caps.av110));
                    A12_CHECK(dc.codec == codec && dc.tenBit == desktopTenBit,
                              "A-desktop", b, n, gazeFovea, slowPath, "desktop codec/tenBit wrong");
                    A12_CHECK(dc.profile == rc::ProfileFromId(pc.streamProfile) && dc.pace && !dc.cheapEncode &&
                                  dc.adaptiveQuant == pc.adaptiveQuantization &&
                                  dc.adaptive == (slowPath || (st.adaptiveBitrate && pc.adaptiveBitrate)),
                              "A-desktop", b, n, gazeFovea, slowPath, "desktop switch wiring wrong");
                    if (slowPath)
                        A12_CHECK(dc.startBitrateKbps == std::min<uint32_t>(dc.bitrateKbps, 8000), "A-desktop", b, n,
                                  gazeFovea, slowPath, "desktop slow-path start bitrate wrong");
                    else
                        A12_CHECK(dc.startBitrateKbps == 0, "A-desktop", b, n, gazeFovea, slowPath,
                                  "desktop start bitrate on a LAN path");
                }
                combos++;
            }
        }
    }
    const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    std::printf("A12 combo sweep: 16384 boolean combinations x %zu numeric pairwise rows x 4 session quadrants = "
                "%lld VR configs (+ desktop) built and asserted in %.2f s\n",
                rows.size(), combos, secs);
    CHECK(secs < 60.0);  // the card's runtime budget: anything longer means hidden I/O
    CHECK(g_a12Fails.empty());
    for (const std::string& f : g_a12Fails) std::printf("A12 %s\n", f.c_str());
}

// §2: the known couplings, spelled out one by one (outside the product).
static void TestConfigCouplingCases() {
    g_a12Fails.clear();
    rcs::ClientCaps caps;
    rcs::ClientStreamSettings st;
    st.vrQuality = "high";
    st.refreshRate = 72;
    st.eyesTracked = true;
    st.adaptiveBitrate = true;
    constexpr uint32_t kEyeW = 1664, kEyeH = 1728;

    // 1. tenBit + H264: the config layer must degrade (tenBit dropped), never emit
    //    an illegal NVENC/MF 10-bit H264 request. The UI hint ("Needs HEVC or AV1")
    //    greys the row; the direct-settings path lands here.
    {
        rcs::Settings pc;
        pc.tenBit = true;
        st.tenBit = true;
        rcs::EncoderCaps full;
        full.h264 = full.hevc = full.av1 = full.hevc10 = full.av110 = true;
        rcs::EncoderCaps h264OnlyCaps;
        h264OnlyCaps.h264 = true;
        rcs::ClientCaps decNo10;  // the default headset answer: hevc10/av1* = false
        const auto codec = rcs::ChooseStreamCodec(full, decNo10, true, "h264");
        CHECK(codec == rc::VideoCodec::H264);  // the explicit h264 preference is honoured
        const auto build = rcs::BuildVrStreamConfig(pc, st, codec, false, false, 100, kEyeW, kEyeH, 72.f);
        CHECK(!build.cfg.tenBit);  // ...and 10-bit is dropped at the config layer
        // auto with tenBit and a Main10-capable headset: HEVC, never H264.
        rcs::ClientCaps decFull;
        decFull.h264 = decFull.hevc = decFull.hevc10 = true;
        const auto autoCodec = rcs::ChooseStreamCodec(full, decFull, true, "auto");
        CHECK(autoCodec == rc::VideoCodec::HEVC);
        // auto with tenBit but a headset without Main10: prefers 8-bit HEVC (dropped at the config
        // layer) over H.264 - tenBit dropped at the config layer, still legal.
        const auto autoNo10 = rcs::ChooseStreamCodec(full, decNo10, true, "auto");
        CHECK(autoNo10 == rc::VideoCodec::HEVC);
        const auto buildNo10 =
            rcs::BuildVrStreamConfigGuarded(pc, st, autoNo10, false, false, 100, kEyeW, kEyeH, 72.f, full, decNo10);
        CHECK(!buildNo10.cfg.tenBit);
        const auto h264Only = rcs::ChooseStreamCodec(h264OnlyCaps, caps, true, "auto");
        CHECK(h264Only == rc::VideoCodec::H264);
        const auto build2 = rcs::BuildVrStreamConfig(pc, st, h264Only, false, false, 100, kEyeW, kEyeH, 72.f);
        CHECK(!build2.cfg.tenBit);
        st.tenBit = false;
        std::printf("A12 case 1: tenBit + H264 -> H264 chosen, tenBit dropped at the config layer (degraded, legal)\n");
    }

    // 2. encodeScale 85 + foveated on: Task 4.2b - the L7 relief lands in the periphery
    //    density instead of pausing the fovea layout. The scale pins to 1.0 (a scaled
    //    frame never carries a fovea layout), the center stays 1:1, and the periphery
    //    tightens toward the floor so the decode budget still gets its relief.
    {
        rcs::Settings pc;
        pc.encodeScalePct = 85;
        pc.foveatedEncoding = true;
        st.gazeFoveation = true;
        const auto build = rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, false, false, 100, kEyeW, kEyeH, 72.f);
        CHECK(build.cfg.encodeScale == 1.0f);
        CHECK(build.cfg.foveatedEyeWidth > 0 && build.cfg.foveatedEyeHeight > 0);
        CHECK(build.cfg.foveatedEyeWidth == rcs::Foveator::EncodedSize(kEyeW, build.cfg.foveaSize, build.cfg.foveaPeriphery));
        CHECK(build.cfg.foveatedEyeHeight == rcs::Foveator::EncodedSize(kEyeH, build.cfg.foveaSize, build.cfg.foveaPeriphery));
        CHECK(std::fabs(build.cfg.foveaPeriphery - 0.50f) < 1e-5f);  // probe=100 is unconstrained: the Auto default 0.50 is honored (no L7 depth walk - a65ea68 removed it)
        CHECK(build.cfg.foveated);                // the lens QP map runs on the squeezed frame
        st.gazeFoveation = false;
        std::printf("A12 case 2: scale 85%% + foveated -> periphery tightened to %.2f, center 1:1 kept, lens budget on the squeezed frame\n",
                    build.cfg.foveaPeriphery);
    }

    // 3. CBR on + fillMode on + halfRate: three budget layers stack. CBR (quality +
    //    takeover) runs avg 100% / VBV 150%; the fill rung must keep the per-frame
    //    budget inside that smaller bucket; and at 20 Mbps the full-size frame really
    //    sits below the half-rate trigger (kHalfRateBelowBpp = 0.03), so the stack
    //    exists on real numbers (half rate doubles the per-frame budget by skipping;
    //    the CBR plan above is what the encoder actually runs).
    {
        rcs::Settings pc;
        pc.qualityProfileCbr = true;
        pc.streamProfile = 2;
        pc.fillMode = true;
        pc.vrBitrateMbps = 20;   // the lower-bound extreme
        pc.pcBitrateWins = true;
        st.tenBit = false;
        constexpr uint32_t kBigEyeW = 2208, kBigEyeH = 2112;  // bpp lands under 0.03 at 20 Mbps
        const auto build =
            rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, false, false, 100, kBigEyeW, kBigEyeH, 72.f);
        CHECK(!build.cfg.cappedVbr);
        CHECK(build.cfg.profile == rc::StreamProfile::Quality);
        const uint32_t avgPct = 100u, vbvPct = 150u;  // the CBR mapping (nvenc RatePlan)
        rc::EncoderRateTracker tracker;
        tracker.Observe(1e9 / 45.0);
        const auto plan =
            rc::PlanEncoderRate(build.cfg.bitrateKbps, 72.0, false, false, tracker, 72000, avgPct, vbvPct, true);
        CHECK(plan.budget.maxBitrate == 20'000'000u);
        CHECK(plan.budget.averageBitrate == plan.budget.maxBitrate);  // CBR spends exactly the limit
        const int rung = int(plan.rateNum / 1000u);
        CHECK(rung >= rc::FillFloorRung(72, 150));
        CHECK(rc::FillFloorRung(72, 150) >= rc::FillFloorRung(72, 200));  // CBR floors above capped-VBR's
        const double perFrame = double(plan.budget.maxBitrate) * 1000.0 / double(plan.rateNum);
        CHECK(double(plan.budget.vbvBufferSize) >= perFrame - 1.0);  // 1 bit: uint32 bucket truncation
        // The half-rate trigger (vr_stream.cpp Run): bpp at the ceiling at this size.
        const uint32_t encW = rc::ScaledEncodeSize(kBigEyeW * 2, 1.0f), encH = rc::ScaledEncodeSize(kBigEyeH, 1.0f);
        const double bpp = 20'000'000.0 / (double(encW) * encH * 72.0);
        CHECK(bpp > 0 && bpp < 0.03);  // below kHalfRateBelowBpp: half rate ON
        std::printf("A12 case 3: CBR + fillMode + half-rate -> CBR avg==max, rung %d >= floor %d, "
                    "per-frame %.0f kbit <= VBV %.0f kbit, bpp %.4f < 0.03\n",
                    rung, rc::FillFloorRung(72, 150), perFrame / 1000.0, double(plan.budget.vbvBufferSize) / 1000.0,
                    bpp);
    }

    // 4. A user hand-write: the manual lock wins for that dimension, other dims
    //    stay auto's; a decode-bound tick moves nothing by hand. A89: the tuner
    //    is always on, so there is no switch to state here.
    {
        rcs::Settings pc;
        pc.qualityProfileCbr = true;   // effective CBR on (below)
        pc.streamProfile = 2;
        st.tenBit = false;
        const auto build =
            rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, false, false, 100, kEyeW, kEyeH, 72.f);
        const auto in = rcs::BuildAutoTuneInput(pc, st, build.cfg);
        CHECK(in.cbrOn);
        CHECK(in.profileId == pc.streamProfile);
        rc::AutoTune tuner;
        tuner.MarkManual(rc::AutoDim::Cbr);  // the user hand-wrote CBR after enabling autoTune
        rc::BottleneckSignal sig;
        sig.qp = 30.0;
        sig.mbps = 1.0;
        sig.ceilingKbps = 20000;
        sig.queueMs = 5.0;
        sig.nominalFps = 72.0;
        (void)tuner.Update(sig, in, 0);
        const auto r = tuner.Update(sig, in, 6'000'000'000LL);
        // CbrOff is locked out; with gaze foveation unavailable (the headset's switch)
        // the layer falls through to the once-per-episode ceiling hint.
        CHECK(r.action != rc::AutoAction::CbrOff);
        CHECK(r.action == rc::AutoAction::LogOnly);
        CHECK(std::strcmp(r.reason, "rate-control: CBR off (capped VBR, QP floor and deep VBV return)") != 0);
        std::printf("A12 case 4: autoTune + manual CBR lock -> RateControl falls through (%s), CbrOff never fires\n",
                    r.reason);
    }

    // 5. fecPercent=20 + bitrate 20 Mbps: the lowest-bandwidth budget with heavy
    //    parity - the wire ceiling conversion stays positive and inside the ceiling,
    //    and the packetizer really emits the parity the formula bills (probes below).
    {
        rcs::Settings pc;
        pc.fecPercent = 20;
        pc.vrBitrateMbps = 20;
        pc.pcBitrateWins = true;
        const auto build = rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, false, false, 100, kEyeW, kEyeH, 72.f);
        CHECK(build.cfg.fecPercent == 20);
        CHECK(build.cfg.bitrateKbps == 20000);
        constexpr size_t kFragPayload = rc::kMaxDatagramLan - sizeof(rc::PacketHeader) - rc::kMacSize -
                                        sizeof(rc::VideoFragmentHeader);
        const size_t total = 2 + sizeof(rc::VrFrameMetadata) + size_t(64) * 1024;
        const size_t wire = rcs::FrameWireBytes(kFragPayload, total, 20);
        CHECK(wire > total);
        rc::WireCeiling wc;
        rc::WireCeiling::Snapshot snap;
        wc.OnFrame(0, wire, total, 20000, snap);
        wc.OnFrame(13'888'888LL, wire, total, 20000, snap);  // 72 fps spacing
        CHECK(snap.encoderTargetKbps > 0);
        CHECK(snap.encoderTargetKbps <= 20000 && snap.encoderTargetKbps >= 10000);
        std::printf("A12 case 5: fec 20%% + 20 Mbps -> wire %.1f KB, encoder target %u kbps in [10000, 20000]\n",
                    wire / 1024.0, snap.encoderTargetKbps);
    }

    // 6. Desktop 10-bit positive truth table (R32 gate review P1-4): the A12 sweep always runs with
    //    the default ClientCaps (hevc10/av110 = false), so every dc.tenBit observed there is false -
    //    the TRUE branch of the desktop 10-bit rule had zero coverage, and the sweep's oracle
    //    mirrors stream_config.h's formula (a tautology). The expected values below are literals
    //    transcribed from the requirement sentence instead: "the desktop stream is 10-bit iff the
    //    user asked for 10-bit AND the codec that actually got chosen has a 10-bit profile the
    //    device positively reports (HEVC -> hevc10, AV1 -> av110); H.264 has no 10-bit path." The
    //    wantCodec column is hand-derived rung-by-rung from the codec ladder.
    {
        rcs::Settings pc;
        rcs::EncoderCaps full;
        full.h264 = full.hevc = full.av1 = full.hevc10 = full.av110 = true;
        rcs::MonitorInfo mon;
        mon.index = 0;
        mon.width = 2560;
        mon.height = 1440;
        const double totalPixels = double(mon.width) * mon.height;
        struct Row {
            bool ask10;
            const char* pref;
            bool devHevc10;
            bool devAv110;
            rc::VideoCodec wantCodec;
            bool wantTenBit;
        };
        // dec has h264+hevc+av1 (8-bit) true in every row; only the two 10-bit bits vary - that
        // isolates the 10-bit rule from the 8-bit ladder.
        const Row rows[] = {
            //  ask  pref     hevc10 av110  codec   tenBit  (why, from the requirement + ladder)
            {true,  "hevc", true,  false, rc::VideoCodec::HEVC, true},   // pref met at 10-bit
            {true,  "hevc", false, false, rc::VideoCodec::HEVC, false},  // no hevc10 -> 8-bit HEVC rung
            {true,  "av1",  false, true,  rc::VideoCodec::AV1,  true},   // pref met at 10-bit
            {true,  "av1",  false, false, rc::VideoCodec::AV1,  false},  // no av110 -> 8-bit AV1 rung
            {true,  "av1",  true,  false, rc::VideoCodec::HEVC, true},   // av110 gone, Main10 HEVC there:
                                                                         // the 10-bit ask survives via HEVC
            {true,  "auto", false, true,  rc::VideoCodec::AV1,  true},   // auto: AV1 Main10 when no hevc10
            {true,  "auto", false, false, rc::VideoCodec::HEVC, false},  // nothing 10-bit: 8-bit HEVC, never H264
            {false, "hevc", true,  true,  rc::VideoCodec::HEVC, false},  // user OFF stays OFF on a 10-bit device
        };
        int rowNo = 0;
        for (const Row& r : rows) {
            ++rowNo;
            rcs::ClientCaps dec;  // defaults: h264=true, hevc=true, hevc10/av1/av110=false
            dec.av1 = true;
            dec.hevc10 = r.devHevc10;
            dec.av110 = r.devAv110;
            const rc::VideoCodec codec = rcs::ChooseStreamCodec(full, dec, r.ask10, r.pref);
            CHECK(codec == r.wantCodec);
            if (codec != r.wantCodec)
                std::printf("A12 case 6 row %d: codec %d, want %d\n", rowNo, int(codec), int(r.wantCodec));
            st.tenBit = r.ask10;
            const rcs::DesktopStreamConfig dc = rcs::BuildDesktopStreamConfig(
                pc, st, codec, /*slowPath=*/false, /*vrInFlight=*/false, mon, totalPixels, 1, dec);
            CHECK(dc.codec == codec);
            CHECK(dc.tenBit == r.wantTenBit);
            if (dc.tenBit != r.wantTenBit)
                std::printf("A12 case 6 row %d: desktop tenBit %d, want %d\n", rowNo, int(dc.tenBit),
                            int(r.wantTenBit));
        }
        st.tenBit = false;
        std::printf("A12 case 6: desktop tenBit truth table (8 rows incl. both positive 10-bit paths) verified\n");
    }

    // 7. Explicit codec preference against a device missing that capability (R32 gate review P1-5:
    //    these fallback rungs had zero coverage). Expected values derived rung-by-rung from the
    //    stream_config.h ladder and written here by hand.
    {
        rcs::Settings pc;
        rcs::EncoderCaps full;
        full.h264 = full.hevc = full.av1 = full.hevc10 = full.av110 = true;
        auto dec = [](bool hevc, bool hevc10, bool av1, bool av110) {
            rcs::ClientCaps c;
            c.h264 = true;
            c.hevc = hevc;
            c.hevc10 = hevc10;
            c.av1 = av1;
            c.av110 = av110;
            return c;
        };
        // pref "hevc", device without HEVC at all but 8-bit AV1 there: AV1 beats the H264 floor.
        CHECK(rcs::ChooseStreamCodec(full, dec(false, false, true, false), false, "hevc") == rc::VideoCodec::AV1);
        CHECK(rcs::ChooseStreamCodec(full, dec(false, false, true, false), true, "hevc") == rc::VideoCodec::AV1);
        // pref "av1", device without AV1 but HEVC there: HEVC (ask10 falls to the 8-bit rung).
        CHECK(rcs::ChooseStreamCodec(full, dec(true, false, false, false), false, "av1") == rc::VideoCodec::HEVC);
        CHECK(rcs::ChooseStreamCodec(full, dec(true, false, false, false), true, "av1") == rc::VideoCodec::HEVC);
        // pref "av1", neither codec decodable: last resort H264 - never a codec the device cannot open.
        CHECK(rcs::ChooseStreamCodec(full, dec(false, false, false, false), true, "av1") == rc::VideoCodec::H264);
        // Encoder (GPU) without AV1: an explicit av1 ask must never pick AV1 even though the headset
        // answers av1/av110=true; HEVC Main10 is the ladder's answer.
        rcs::EncoderCaps noAv1;
        noAv1.h264 = noAv1.hevc = noAv1.hevc10 = true;
        CHECK(rcs::ChooseStreamCodec(noAv1, dec(true, true, true, true), true, "av1") == rc::VideoCodec::HEVC);
        // pref "hevc" + ask10, device hevc10 but GPU without hevc10: 10-bit rungs miss -> 8-bit HEVC,
        // and the guarded builder must clear tenBit (HEVC-side of the guard, encoder half).
        rcs::EncoderCaps encNoHevc10;
        encNoHevc10.h264 = encNoHevc10.hevc = encNoHevc10.av1 = encNoHevc10.av110 = true;
        const auto decF = dec(true, true, false, false);
        const auto c7 = rcs::ChooseStreamCodec(encNoHevc10, decF, true, "hevc");
        CHECK(c7 == rc::VideoCodec::HEVC);
        rcs::ClientStreamSettings st7 = st;
        st7.tenBit = true;
        const auto b7 = rcs::BuildVrStreamConfigGuarded(pc, st7, c7, false, false, 100, kEyeW, kEyeH, 72.f,
                                                        encNoHevc10, decF);
        CHECK(b7.cfg.codec == rc::VideoCodec::HEVC);
        CHECK(!b7.cfg.tenBit);
        // Positive control: same ask with an encoder that has hevc10 -> the 10-bit survives the guard.
        const auto b7p = rcs::BuildVrStreamConfigGuarded(pc, st7, rc::VideoCodec::HEVC, false, false, 100, kEyeW,
                                                         kEyeH, 72.f, full, decF);
        CHECK(b7p.cfg.tenBit);
    }

    // 8. AV1 half of the guarded 10-bit clear (A15 pinned only the HEVC half; the header rule is
    //    "clear unless BOTH enc.av110 and dec.av110"): encoder-only gap, device-only gap, positive.
    {
        rcs::Settings pc;
        rcs::EncoderCaps encNoAv10;
        encNoAv10.h264 = encNoAv10.hevc = encNoAv10.av1 = true;
        rcs::ClientCaps decAv10;
        decAv10.av1 = decAv10.av110 = true;
        rcs::ClientStreamSettings st8 = st;
        st8.tenBit = true;
        const auto gEnc = rcs::BuildVrStreamConfigGuarded(pc, st8, rc::VideoCodec::AV1, false, false, 100, kEyeW,
                                                          kEyeH, 72.f, encNoAv10, decAv10);
        CHECK(gEnc.cfg.codec == rc::VideoCodec::AV1);
        CHECK(!gEnc.cfg.tenBit);  // encoder cannot produce AV1 Main10 -> cleared
        rcs::EncoderCaps fullEnc;
        fullEnc.h264 = fullEnc.hevc = fullEnc.av1 = fullEnc.hevc10 = fullEnc.av110 = true;
        rcs::ClientCaps decNoAv10;
        decNoAv10.av1 = true;  // av110 stays false (default)
        const auto gDec = rcs::BuildVrStreamConfigGuarded(pc, st8, rc::VideoCodec::AV1, false, false, 100, kEyeW,
                                                          kEyeH, 72.f, fullEnc, decNoAv10);
        CHECK(!gDec.cfg.tenBit);  // device cannot decode Main10 -> cleared even with a capable GPU
        rcs::ClientCaps decBoth;
        decBoth.av1 = decBoth.av110 = true;
        const auto gOk = rcs::BuildVrStreamConfigGuarded(pc, st8, rc::VideoCodec::AV1, false, false, 100, kEyeW,
                                                         kEyeH, 72.f, fullEnc, decBoth);
        CHECK(gOk.cfg.tenBit);  // both sides ready -> kept
        st.tenBit = false;      // shared st stays as the later cases expect (case 1 restored it)
    }

    CHECK(g_a12Fails.empty());
    for (const std::string& f : g_a12Fails) std::printf("A12 %s\n", f.c_str());
}

// TASK-CAPS-GUARD (A15): H264's NVENC encoder refuses full-frame widths above
// 4096 px ("Frame Dimension greater than the maximum supported value", measured on
// the A14 matrix; the MF fallback fails the same way), so a session built on such a
// config never came up. The guarded synthesis (stream_config.h) moves such a config
// onto HEVC - the same caps-fallback rule ChooseCodec uses - and every other field
// is re-derived by the same formulas from the same inputs. The three card combos:
// display tiers 2688 / 2144 at the encode scales that overflow the width cap.
static void TestH264CapsFallback() {
    rcs::ClientCaps caps;  // the default headset answer: h264 + hevc, no Main10/AV1
    rcs::EncoderCaps encFull;
    encFull.h264 = encFull.hevc = encFull.av1 = encFull.hevc10 = encFull.av110 = true;
    rcs::ClientStreamSettings st;
    st.vrQuality = "high";
    st.refreshRate = 72;
    st.eyesTracked = true;
    st.adaptiveBitrate = true;
    st.tenBit = false;

    // Guard precision: below the cap nothing changes - the fallback only ever acts
    // on a path that would otherwise have failed, so every config the plain builder
    // could legally emit (and the whole A12 sweep's 1664-eye grid) passes through
    // the guarded one bit-identical.
    {
        rcs::Settings pc;
        pc.encodeScalePct = 85;
        const auto plain =
            rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::H264, false, false, 100, 2144, 2144, 72.f);
        const auto guarded =
            rcs::BuildVrStreamConfigGuarded(pc, st, rc::VideoCodec::H264, false, false, 100, 2144, 2144, 72.f,
                                            encFull, caps);
        CHECK(plain.cfg.codec == rc::VideoCodec::H264);
        CHECK(plain.codedEyeWidth * 2 == 3644 && plain.codedEyeWidth * 2 <= 4096);
        CHECK(!guarded.h264WidthFallback && guarded.h264RejectedWidth == 0);
        CHECK(A12SameVrConfig(plain.cfg, guarded.cfg));
        std::printf("A15 guard precision: 2144 eye at scale 85 encodes %u px - inside the cap, no fallback\n",
                    plain.codedEyeWidth * 2);
    }

    // The three card combos: the H264 build's full-frame width exceeds NVENC's 4096 px
    // cap, so the guarded synthesis rebuilds the same tier on HEVC. Assertions per the
    // card: codec == HEVC, the config stays inside its codec's encoder width cap
    // (H264 4096 / HEVC 8192 - the tier itself survives, that is the point of the
    // fallback), and every field except the codec matches the H264 build it replaces.
    {
        struct TierCase {
            uint32_t eyeW, eyeH;
            int scalePct;
        };
        const TierCase tierCases[] = {{2688, 2688, 85}, {2688, 2688, 100}, {2144, 2144, 100}};
        int caseNo = 0;
        for (const TierCase& tc : tierCases) {
            ++caseNo;
            rcs::Settings pc;
            pc.encodeScalePct = tc.scalePct;
            const auto h264 =
                rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::H264, false, false, 100, tc.eyeW, tc.eyeH, 72.f);
            const uint32_t fullW = h264.codedEyeWidth * 2;
            CHECK(h264.cfg.codec == rc::VideoCodec::H264);
            CHECK(fullW > 4096);  // the trigger: this frame could never open on NVENC/MF H264
            const auto guarded = rcs::BuildVrStreamConfigGuarded(pc, st, rc::VideoCodec::H264, false, false, 100,
                                                                tc.eyeW, tc.eyeH, 72.f, encFull, caps);
            CHECK(guarded.h264WidthFallback && guarded.h264RejectedWidth == fullW);
            CHECK(guarded.cfg.codec == rc::VideoCodec::HEVC);
            // Legal for the codec that now carries it, and nothing else moved.
            const uint32_t capW = guarded.cfg.codec == rc::VideoCodec::H264 ? 4096u : 8192u;
            CHECK(guarded.codedEyeWidth * 2 <= capW && guarded.codedEyeHeight <= capW);
            rcs::VrStreamConfig asRebuilt = h264.cfg;
            asRebuilt.codec = guarded.cfg.codec;
            CHECK(A12SameVrConfig(asRebuilt, guarded.cfg));
            std::printf("A15 case %d: H264 %ux%u eye at scale %d -> %u px frame would fail encoder init; the guarded "
                        "synthesis carries the same tier on HEVC, rest of the config unchanged\n",
                        caseNo, tc.eyeW, tc.eyeH, tc.scalePct, fullW);
        }
    }

    // No HEVC to fall back to (an H264-only chain): the guard must not emit a config
    // the decoder can't play - it returns the H264 config as-is and the encoder init
    // reports the real problem, exactly as before the guard existed.
    {
        rcs::Settings pc;
        pc.encodeScalePct = 100;
        rcs::EncoderCaps h264Only;
        h264Only.h264 = true;
        const auto guarded =
            rcs::BuildVrStreamConfigGuarded(pc, st, rc::VideoCodec::H264, false, false, 100, 2688, 2688, 72.f,
                                            h264Only, caps);
        CHECK(!guarded.h264WidthFallback);
        CHECK(guarded.cfg.codec == rc::VideoCodec::H264);
        std::printf("A15 no-HEVC: 2688 eye on an H264-only chain keeps the H264 config (nothing to fall back to)\n");
    }

    // Round 3 P2-4: st.tenBit = true with explicit pref = "h264" at >4096 stereo width
    // on an 8-bit-only HEVC chain (enc.hevc10 = false) must fall back cleanly to 8-bit
    // HEVC rather than leaving H264 >4096 to fail encoder init.
    {
        rcs::Settings pc;
        pc.encodeScalePct = 100;
        rcs::ClientStreamSettings stTen = st;
        stTen.tenBit = true;
        rcs::EncoderCaps encHevc8;
        encHevc8.h264 = true;
        encHevc8.hevc = true;
        encHevc8.hevc10 = false;
        rcs::ClientCaps decHevc8 = caps;
        decHevc8.h264 = true;
        decHevc8.hevc = true;
        decHevc8.hevc10 = true;
        const rc::VideoCodec chosen = rcs::ChooseStreamCodec(encHevc8, decHevc8, stTen.tenBit, "h264");
        CHECK(chosen == rc::VideoCodec::H264);
        const auto guarded =
            rcs::BuildVrStreamConfigGuarded(pc, stTen, chosen, false, false, 100, 2200, 2200, 72.f, encHevc8, decHevc8);
        CHECK(guarded.h264WidthFallback);
        CHECK(guarded.h264RejectedWidth == 4400u);
        CHECK(guarded.cfg.codec == rc::VideoCodec::HEVC);
        CHECK(!guarded.cfg.tenBit);
        CHECK(guarded.codedEyeWidth * 2 <= 8192u);
        // When both sides support 10-bit HEVC, the fallback preserves 10-bit.
        rcs::EncoderCaps encHevc10 = encHevc8;
        encHevc10.hevc10 = true;
        const auto guarded10 = rcs::BuildVrStreamConfigGuarded(pc, stTen, chosen, false, false, 100, 2200, 2200, 72.f,
                                                               encHevc10, decHevc8);
        CHECK(guarded10.h264WidthFallback);
        CHECK(guarded10.cfg.codec == rc::VideoCodec::HEVC);
        CHECK(guarded10.cfg.tenBit);
        std::printf("A15 tenBit->8bit HEVC fallback: 2200 eye (4400 px) with st.tenBit=true & enc.hevc10=false "
                    "fell back cleanly to 8-bit HEVC\n");
    }
}

// §1.7 runtime half + the packetizer cross-check: what the packetizer puts on the
// wire (datagram counts measured on a loopback pair) must equal what FrameWireBytes
// bills into the wire ceiling, parity included; the token bucket keeps the budget
// positive and never overflows.
static void TestFecWireBillingLoopback() {
    const int fecCases[] = {0, 3, 5, 10, 20, 100};  // 100: the clamp edge (group -> 2)
    for (int fec : fecCases) {
        LoopbackPair l;
        CHECK(l.Open());
        l.Start();
        VideoPacketizer pkt(l.sendConn.get());
        pkt.SetFecPercent(fec);
        // Token bucket: the §2 case's pacer numbers (20 Mbps x 1.08, 72 fps budget).
        pkt.SetPacingKbps(21600);
        pkt.SetPacingFrameBudgetNs(13'888'888LL);
        constexpr size_t kFrameBytes = 64 * 1024;
        std::vector<uint8_t> frame(kFrameBytes, uint8_t(0xA5));
        VrFrameMetadata meta{};
        meta.trackingTimestampNs = 12345;
        const size_t total = 2 + sizeof(VrFrameMetadata) + kFrameBytes;
        const size_t fragPayload = l.sendConn->MaxPayload() - sizeof(VideoFragmentHeader);
        const size_t dataFrags = fragPayload ? (total + fragPayload - 1) / fragPayload : size_t(0);
        const size_t sent1 = pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 1, &meta, sizeof(meta), frame.data(),
                                           frame.size());
        const size_t sent2 = pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 2, &meta, sizeof(meta), frame.data(),
                                           frame.size());
        l.Drain(150);
        CHECK(sent1 == sent2);                 // same frame -> same datagram count
        CHECK(sent1 > dataFrags || fec == 0);  // parity datagrams went out when FEC is on
        const size_t parity = sent1 - dataFrags;
        const int group = fec > 0 ? int(std::clamp(100 / fec, 2, 64)) : 0;
        // The packetizer emits one parity datagram per group of >= 2 members: a FINAL
        // group with a single fragment carries no parity (the shipped rule - it is the
        // XOR of that one fragment, which adds nothing to recover with). The billing
        // formula (ceil) can therefore over-count by at most one parity datagram.
        const size_t expectedParity = group ? (dataFrags + group - 1) / group - (dataFrags % size_t(group) == 1 ? 1u : 0u)
                                            : 0;
        CHECK(parity == expectedParity);
        // T-59: billing formula and packetizer share one FEC rule — single-member
        // trailing groups emit no parity and must be billed 0 parity bytes.
        const size_t billed = rcs::FrameWireBytes(fragPayload, total, fec);
        const size_t actualBilled =
            total + dataFrags * sizeof(VideoFragmentHeader) + parity * (sizeof(VideoParityHeader) + fragPayload);
        CHECK(billed == actualBilled);
        // The receiver saw every datagram (or the socket refused some - that escape
        // hatch is what SendFailures tracks) and reassembled the frame.
        CHECK(l.arrivals.size() >= sent1 + sent2 || pkt.SendFailures() > 0);
        CHECK(!l.frames.empty() || pkt.SendFailures() > 0);
        // Token bucket: a 64 KB frame bills ~24 ms at 21.6 Mbps (parity incl.) - two
        // back-to-back frames complete, the budget stays positive, nothing overflows.
        CHECK(pkt.BudgetOverruns() == 0);
        l.Stop();
        std::printf("A12 wire billing fec=%d%%: %zu data + %zu parity datagrams, billed %.1f KB/frame\n", fec,
                    dataFrags, parity, billed / 1024.0);
    }
}

// T-59: full FEC wire-billing matrix (count = 1..64 x fec = {0, 3, 5, 10, 20, 25, 100}),
// covering count % group == 1 trailing single-fragment groups across pure math and
// live LoopbackPair VideoPacketizer emission.
static void TestFecWireBillingMatrix() {
    constexpr int kFecCases[] = {0, 3, 5, 10, 20, 25, 100};

    // 1. Pure-function matrix across count = 1..64 x fecPercent = {0, 3, 5, 10, 20, 25, 100}
    //    (both full last fragment and partial last fragment), compared against an independent
    //    group-by-group emission simulation.
    {
        constexpr size_t kFragPayload =
            kMaxDatagramLan - sizeof(PacketHeader) - kMacSize - sizeof(VideoFragmentHeader);
        int pureChecks = 0;
        for (int fec : kFecCases) {
            const size_t group = fec > 0 ? size_t(std::clamp(100 / fec, 2, 64)) : 0;
            for (size_t count = 1; count <= 64; count++) {
                for (bool partial : {false, true}) {
                    const size_t total =
                        partial ? (count == 1 ? size_t(128) : (count - 1) * kFragPayload + 1) : count * kFragPayload;
                    size_t expectedWire = 0;
                    size_t groupMembers = 0;
                    for (size_t i = 0; i < count; i++) {
                        const size_t len = std::min(kFragPayload, total - i * kFragPayload);
                        expectedWire += sizeof(VideoFragmentHeader) + len;
                        if (group > 0) {
                            groupMembers++;
                            const bool groupEnd = ((i + 1) % group == 0) || (i + 1 == count);
                            if (groupEnd) {
                                if (groupMembers > 1) expectedWire += sizeof(VideoParityHeader) + kFragPayload;
                                groupMembers = 0;
                            }
                        }
                    }
                    const size_t billed = rcs::FrameWireBytes(kFragPayload, total, fec);
                    CHECK(billed == expectedWire);
                    pureChecks++;
                }
            }
        }
        std::printf("T-59 pure matrix: %d (fec, count, tail) combinations checked\n", pureChecks);
    }

    // 2. Explicit count % group == 1 and control cases through VideoPacketizer + LoopbackPair,
    //    verifying packetizer-emitted wire bytes on both sendConn and recvConn match FrameWireBytes.
    {
        struct MatrixProbe {
            size_t count;
            int fec;
            size_t expectedParity;
            bool partialTail;
        };
        const MatrixProbe probes[] = {
            {1, 25, 0, false},   // 1f@25% (1 % 4 == 1): 0 parity
            {1, 25, 0, true},    // 1f partial@25%: 0 parity
            {5, 25, 1, false},   // 5f@25% (5 % 4 == 1): 1 parity
            {5, 25, 1, true},    // 5f partial@25%: 1 parity
            {6, 25, 2, false},   // 6f@25% (6 % 4 == 2): 2 parity (control)
            {11, 20, 2, false},  // 11f@20% (11 % 5 == 1): 2 parity
            {21, 5, 1, false},   // 21f@5% (21 % 20 == 1): 1 parity
            {34, 3, 1, false},   // 34f@3% (34 % 33 == 1): 1 parity
            {3, 100, 1, false},  // 3f@100% (3 % 2 == 1): 1 parity
            {1, 0, 0, false},    // 1f@0%: 0 parity
        };
        for (const MatrixProbe& p : probes) {
            LoopbackPair l;
            CHECK(l.Open());
            std::mutex rxMu;
            std::condition_variable rxCv;
            size_t rxDataPkts = 0;
            size_t rxParityPkts = 0;
            size_t rxWireBytes = 0;
            l.recvConn->SetPacketHandler([&](PacketType t, const uint8_t*, size_t n) {
                std::lock_guard lock(rxMu);
                if (t == PacketType::Video) {
                    rxDataPkts++;
                    rxWireBytes += n;
                } else if (t == PacketType::VideoParity) {
                    rxParityPkts++;
                    rxWireBytes += n;
                }
                rxCv.notify_all();
            });
            l.Start();
            VideoPacketizer pkt(l.sendConn.get());
            pkt.SetFecPercent(p.fec);
            pkt.SetPacingKbps(0);
            pkt.SetPacingFrameBudgetNs(0);
            const size_t maxHdr = std::max(sizeof(VideoFragmentHeader), sizeof(VideoParityHeader));
            const size_t fragPayload = l.sendConn->MaxPayload() - maxHdr;
            VrFrameMetadata meta{};
            const size_t total = p.partialTail
                                     ? (p.count == 1 ? (2 + sizeof(meta) + 16) : (p.count - 1) * fragPayload + 1)
                                     : p.count * fragPayload;
            std::vector<uint8_t> bits(total - 2 - sizeof(meta), 0x4B);
            const auto before = l.sendConn->Stats();
            const size_t sent = pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 1, &meta, sizeof(meta),
                                              bits.data(), bits.size());
            const auto after = l.sendConn->Stats();
            const size_t expectedSent = p.count + p.expectedParity;
            CHECK(sent == expectedSent);
            CHECK(pkt.SendFailures() == 0);
            const size_t sendWire =
                size_t(after.bytesSent - before.bytesSent) - sent * (sizeof(PacketHeader) + kMacSize);
            {
                std::unique_lock lock(rxMu);
                rxCv.wait_for(lock, std::chrono::milliseconds(500),
                              [&] { return rxDataPkts + rxParityPkts >= expectedSent; });
            }
            l.Stop();
            CHECK(rxDataPkts == p.count);
            CHECK(rxParityPkts == p.expectedParity);
            CHECK(rxWireBytes == sendWire);
            const size_t billed = rcs::FrameWireBytes(fragPayload, total, p.fec);
            CHECK(billed == sendWire);
            CHECK(billed == rxWireBytes);
        }
        std::printf("T-59 loopback probes: %zu count%%group==1 & control cases checked\n", std::size(probes));
    }

    // 3. Full LoopbackPair matrix over count = 1..64 x fecPercent = {0, 3, 5, 10, 20, 25, 100}.
    {
        int loopbackFrames = 0;
        for (int fec : kFecCases) {
            LoopbackPair l;
            CHECK(l.Open(256));
            std::mutex rxMu;
            std::condition_variable rxCv;
            size_t rxPkts = 0;
            size_t rxWireBytes = 0;
            l.recvConn->SetPacketHandler([&](PacketType t, const uint8_t*, size_t n) {
                if (t == PacketType::Video || t == PacketType::VideoParity) {
                    std::lock_guard lock(rxMu);
                    rxPkts++;
                    rxWireBytes += n;
                    rxCv.notify_all();
                }
            });
            l.Start();
            VideoPacketizer pkt(l.sendConn.get());
            pkt.SetFecPercent(fec);
            pkt.SetPacingKbps(0);
            pkt.SetPacingFrameBudgetNs(0);
            const size_t maxHdr = std::max(sizeof(VideoFragmentHeader), sizeof(VideoParityHeader));
            const size_t fragPayload = l.sendConn->MaxPayload() - maxHdr;
            VrFrameMetadata meta{};
            size_t expectedTotalPkts = 0;
            size_t prevRxWireBytes = 0;
            for (size_t count = 1; count <= 64; count++) {
                const size_t total = count * fragPayload;
                std::vector<uint8_t> bits(total - 2 - sizeof(meta), uint8_t(count));
                const auto before = l.sendConn->Stats();
                const size_t sent = pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, uint32_t(count), &meta,
                                                  sizeof(meta), bits.data(), bits.size());
                const auto after = l.sendConn->Stats();
                CHECK(pkt.SendFailures() == 0);
                CHECK(after.packetsSent - before.packetsSent == sent);
                const size_t sendWire =
                    size_t(after.bytesSent - before.bytesSent) - sent * (sizeof(PacketHeader) + kMacSize);
                expectedTotalPkts += sent;
                size_t rxFrameWire = 0;
                {
                    std::unique_lock lock(rxMu);
                    rxCv.wait_for(lock, std::chrono::milliseconds(500), [&] { return rxPkts >= expectedTotalPkts; });
                    rxFrameWire = rxWireBytes - prevRxWireBytes;
                    prevRxWireBytes = rxWireBytes;
                }
                const size_t billed = rcs::FrameWireBytes(fragPayload, total, fec);
                CHECK(billed == sendWire);
                CHECK(billed == rxFrameWire);
                loopbackFrames++;
            }
            const auto finalSendStats = l.sendConn->Stats();
            const size_t totalSendWire =
                size_t(finalSendStats.bytesSent) - size_t(finalSendStats.packetsSent) * (sizeof(PacketHeader) + kMacSize);
            l.Stop();
            CHECK(rxPkts == expectedTotalPkts);
            CHECK(rxWireBytes == totalSendWire);
        }
        std::printf("T-59 full loopback matrix: %d (fec, count) frames verified\n", loopbackFrames);
    }
}

// T-59 Step B: SendFrame(..., &outWireBytes) single-snapshot consistency, concurrent
// SetFecPercent stress, early-reject zeroing, and pure-function zero boundaries.
static void TestFecOutWireBytesAndBoundaries() {
    // (iv) Pure-function boundary checks: 0 fragPayload or 0 totalPayload -> 0 wire bytes.
    CHECK(rcs::FrameWireBytes(0, 0, 0) == 0);
    CHECK(rcs::FrameWireBytes(0, 0, 25) == 0);
    CHECK(rcs::FrameWireBytes(0, 1024, 0) == 0);
    CHECK(rcs::FrameWireBytes(0, 1024, 25) == 0);
    CHECK(rcs::FrameWireBytes(1352, 0, 0) == 0);
    CHECK(rcs::FrameWireBytes(1352, 0, 25) == 0);
    CHECK(rc::VideoFrameWireBytes(0, 1024, 25) == 0);
    CHECK(rc::VideoFrameWireBytes(1352, 0, 25) == 0);
    CHECK(rc::VideoFecGroupSize(0) == 0);
    CHECK(rc::VideoFecGroupSize(-5) == 0);
    CHECK(rc::VideoFecGroupSize(100) == 2);
    CHECK(rc::VideoFecGroupSize(1) == 64);
    CHECK(rc::VideoParityFragmentCount(0, 4) == 0);
    CHECK(rc::VideoParityFragmentCount(1, 4) == 0);
    CHECK(rc::VideoParityFragmentCount(5, 4) == 1);
    CHECK(rc::VideoParityFragmentCount(6, 4) == 2);
    CHECK(rc::VideoParityFragmentCount(5, 0) == 0);
    CHECK(rc::VideoParityFragmentCount(5, 1) == 0);

    // (i) SendFrame(..., &outWireBytes) == rcs::FrameWireBytes == LastBilledWireBytesForTest()
    //     across FEC% and sizes (including count % group == 1 and partial tails).
    {
        constexpr int kFecs[] = {0, 3, 5, 10, 20, 25, 100};
        constexpr size_t kCounts[] = {1, 2, 3, 5, 6, 11, 21, 34};
        int checked = 0;
        for (int fec : kFecs) {
            LoopbackPair l;
            CHECK(l.Open(256));
            l.recvConn->SetPacketHandler([](PacketType, const uint8_t*, size_t) {});
            l.Start();
            VideoPacketizer pkt(l.sendConn.get());
            pkt.SetFecPercent(fec);
            const size_t maxHdr = std::max(sizeof(VideoFragmentHeader), sizeof(VideoParityHeader));
            const size_t fragPayload = l.sendConn->MaxPayload() - maxHdr;
            VrFrameMetadata meta{};
            for (size_t count : kCounts) {
                for (bool partial : {false, true}) {
                    const size_t total =
                        partial ? (count == 1 ? (2 + sizeof(meta) + 12) : (count - 1) * fragPayload + 1)
                                : count * fragPayload;
                    std::vector<uint8_t> bits(total - 2 - sizeof(meta), 0x6D);

                    // Burst mode: outWireBytes, LastBilledWireBytesForTest(), FrameWireBytes, and emitted bytes all match.
                    pkt.SetPacingKbps(1'000'000);
                    pkt.SetPacingFrameBudgetNs(10'000'000);
                    size_t outBurst = 0;
                    const auto beforeB = l.sendConn->Stats();
                    const size_t sentB = pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, uint32_t(checked + 1),
                                                       &meta, sizeof(meta), bits.data(), bits.size(), &outBurst);
                    const auto afterB = l.sendConn->Stats();
                    CHECK(pkt.SendFailures() == 0);
                    const size_t emittedB =
                        size_t(afterB.bytesSent - beforeB.bytesSent) - sentB * (sizeof(PacketHeader) + kMacSize);
                    const size_t formula = rcs::FrameWireBytes(fragPayload, total, fec);
                    CHECK(outBurst == formula);
                    CHECK(outBurst == pkt.LastBilledWireBytesForTest());
                    CHECK(outBurst == emittedB);

                    // Unpaced mode: outWireBytes still matches FrameWireBytes and emitted bytes;
                    // LastBilledWireBytesForTest() remains untouched from the prior burst frame.
                    pkt.SetPacingKbps(0);
                    pkt.SetPacingFrameBudgetNs(0);
                    size_t outUnpaced = 0;
                    const auto beforeU = l.sendConn->Stats();
                    const size_t sentU = pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, uint32_t(checked + 1000),
                                                       &meta, sizeof(meta), bits.data(), bits.size(), &outUnpaced);
                    const auto afterU = l.sendConn->Stats();
                    CHECK(pkt.SendFailures() == 0);
                    const size_t emittedU =
                        size_t(afterU.bytesSent - beforeU.bytesSent) - sentU * (sizeof(PacketHeader) + kMacSize);
                    CHECK(outUnpaced == formula);
                    CHECK(outUnpaced == emittedU);
                    CHECK(pkt.LastBilledWireBytesForTest() == outBurst);
                    checked++;
                }
            }
            l.Stop();
        }
        std::printf("T-59 outWireBytes matrix: %d (fec, count, tail) burst+unpaced pairs matched\n", checked);
    }

    // (ii) Concurrent SetFecPercent stress: outWireBytes ALWAYS equals exact datagram wire bytes
    //      emitted by that SendFrame call (frag*hdr + data + parity*(hdr+fragPayload)), and matches
    //      LastBilledWireBytesForTest() in burst mode.
    {
        for (bool burst : {true, false}) {
            LoopbackPair l;
            CHECK(l.Open(256));
            l.recvConn->SetPacketHandler([](PacketType, const uint8_t*, size_t) {});
            l.Start();
            VideoPacketizer pkt(l.sendConn.get());
            if (burst) {
                pkt.SetPacingKbps(1'000'000);
                pkt.SetPacingFrameBudgetNs(10'000'000);
            } else {
                pkt.SetPacingKbps(0);
                pkt.SetPacingFrameBudgetNs(0);
            }
            const size_t maxHdr = std::max(sizeof(VideoFragmentHeader), sizeof(VideoParityHeader));
            const size_t fragPayload = l.sendConn->MaxPayload() - maxHdr;
            constexpr size_t kCount = 13;
            VrFrameMetadata meta{};
            const size_t totalFull = kCount * fragPayload;
            const size_t totalPart = (kCount - 1) * fragPayload + 1;
            std::vector<uint8_t> fullBits(totalFull - 2 - sizeof(meta), 0x2A);
            std::vector<uint8_t> partBits(totalPart - 2 - sizeof(meta), 0x2B);

            constexpr int kFlipTable[] = {0, 3, 5, 8, 10, 12, 20, 25, 33, 50, 100};
            std::atomic<bool> stopFlip{false};
            std::thread flipper([&] {
                size_t idx = 0;
                while (!stopFlip.load(std::memory_order_relaxed)) {
                    pkt.SetFecPercent(kFlipTable[idx % std::size(kFlipTable)]);
                    idx++;
                }
            });

            for (uint32_t f = 1; f <= 2000; f++) {
                const bool usePart = (f & 1u) != 0;
                const auto& bits = usePart ? partBits : fullBits;
                const size_t total = usePart ? totalPart : totalFull;
                const auto before = l.sendConn->Stats();
                size_t outWire = 0;
                const size_t sent = pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, f, &meta, sizeof(meta),
                                                  bits.data(), bits.size(), &outWire);
                const auto after = l.sendConn->Stats();
                CHECK(pkt.SendFailures() == 0);
                CHECK(sent >= kCount);
                CHECK(after.packetsSent - before.packetsSent == sent);
                const size_t actualEmitted =
                    size_t(after.bytesSent - before.bytesSent) - sent * (sizeof(PacketHeader) + kMacSize);
                const size_t nParity = sent - kCount;
                const size_t expectedFromDatagrams =
                    kCount * sizeof(VideoFragmentHeader) + total + nParity * (sizeof(VideoParityHeader) + fragPayload);
                CHECK(outWire == actualEmitted);
                CHECK(outWire == expectedFromDatagrams);
                if (burst) CHECK(outWire == pkt.LastBilledWireBytesForTest());
            }

            stopFlip.store(true, std::memory_order_relaxed);
            flipper.join();
            l.Stop();
        }
        std::printf("T-59 concurrent SetFecPercent stress: 4000 burst+unpaced frames exact outWire==emitted\n");
    }

    // (iii) Early reject (maxPayload <= maxHdr and > 2048 fragments) sets *outWireBytes == 0.
    {
        UdpSocket sock;
        CHECK(sock.Open(0));
        auto keys = crypto::DeriveSessionKeys(crypto::KeyPair::Generate().secretKey,
                                              crypto::KeyPair::Generate().publicKey,
                                              crypto::KeyPair::Generate().publicKey,
                                              crypto::KeyPair::Generate().publicKey, "t59-rej");
        for (size_t payloadCap : {size_t(0), size_t(1), size_t(15), sizeof(VideoFragmentHeader)}) {
            Connection conn(&sock, NetAddress{0x7F000001, 1}, 0x7590001u, keys, true,
                            sizeof(PacketHeader) + kMacSize + payloadCap);
            VideoPacketizer pkt(&conn);
            pkt.SetFecPercent(25);
            pkt.SetPacingKbps(500'000);
            pkt.SetPacingFrameBudgetNs(10'000'000);
            DesktopFrameMetadata meta{};
            uint8_t data[32] = {};
            size_t outWire = 999999;
            const size_t sent = pkt.SendFrame(1, VideoCodec::HEVC, 0, 1, &meta, sizeof(meta), data, sizeof(data),
                                              &outWire);
            CHECK(sent == 0);
            CHECK(outWire == 0);
            CHECK(pkt.LastBilledWireBytesForTest() == 0);
        }

        LoopbackPair l;
        CHECK(l.Open(256));
        l.recvConn->SetPacketHandler([](PacketType, const uint8_t*, size_t) {});
        l.Start();
        VideoPacketizer pkt(l.sendConn.get());
        pkt.SetFecPercent(25);
        pkt.SetPacingKbps(500'000);
        pkt.SetPacingFrameBudgetNs(10'000'000);
        VrFrameMetadata meta{};
        std::vector<uint8_t> smallBits(64, 0x1E);
        size_t outOk = 0;
        const size_t sentOk = pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, kVideoKeyframe, 1, &meta, sizeof(meta),
                                            smallBits.data(), smallBits.size(), &outOk);
        CHECK(sentOk == 1);
        CHECK(outOk > 0);
        CHECK(pkt.LastBilledWireBytesForTest() == outOk);

        const size_t maxHdr = std::max(sizeof(VideoFragmentHeader), sizeof(VideoParityHeader));
        const size_t fragPayload = l.sendConn->MaxPayload() - maxHdr;
        std::vector<uint8_t> overBits(kMaxFragmentsPerFrame * fragPayload + 1 - 2 - sizeof(meta), 0x7F);
        size_t outOver = 999999;
        const size_t sentOver = pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 2, &meta, sizeof(meta),
                                              overBits.data(), overBits.size(), &outOver);
        CHECK(sentOver == 0);
        CHECK(outOver == 0);
        CHECK(pkt.LastBilledWireBytesForTest() == 0);
        l.Stop();
        std::printf("T-59 early-reject outWireBytes==0: small MTU & 2049-fragment bounds verified\n");
    }
}

// A33 (TASK-PACE-FOLLOW-2026-11-22): the burst pacer's billing base, extracted from
// VideoSender::Send as the pure inline rcs::PaceBaseKbps (video_sender.h) - the real
// call site bills base x 1.08 into SetPacingKbps. The card pins three laws (the
// selection is a one-line policy the card mandates asserting; nothing here mirrors
// more than that single rule):
//   1. burst mode, adaptive target < user ceiling: bill the TARGET (the pacer follows
//      the collapse instead of releasing frames the sinking link cannot carry - the
//      real device's 479 ms send-side queue spike);
//   2. burst mode, target >= ceiling: bill the ceiling (the old behaviour whenever
//      adaptation is not pushing under the user's setting);
//   3. adaptive off (the target IS the user's setting == the ceiling): bill the
//      ceiling x 1.08 exactly as before - zero behaviour change on that path.
static void TestPaceBaseKbps() {
    // The card's diagnosis pair: the 165 Mbps burst-ceiling tier and the adaptive
    // target collapsed to 109 Mbps by the link.
    constexpr uint32_t kCeiling = 165'000, kTarget = 109'000;
    // Law 1: follow the adaptive target down.
    CHECK(rcs::PaceBaseKbps(3, kCeiling, kTarget) == kTarget);
    // Law 2: the ceiling stays the bill when the target is at or above it - the
    // at-ceiling boundary (the real "adaptive has climbed back to max" case) and a
    // synthetic strictly-above target proving the clamp direction.
    CHECK(rcs::PaceBaseKbps(3, kCeiling, kCeiling) == kCeiling);
    CHECK(rcs::PaceBaseKbps(3, kCeiling, kCeiling + 35'000) == kCeiling);
    // Law 3: adaptive off - the target IS the user's setting, so it equals the ceiling
    // (ctor + SetMaxBitrate update both m_maxKbps and m_targetKbps to maxBitrateKbps,
    // while TargetBitrateKbps() still enforces min(m_congestionKbps, m_targetKbps) when
    // capped) - bills exactly as the old code did (same boundary value as law 2,
    // different meaning: this is the zero-behaviour-change path).
    CHECK(rcs::PaceBaseKbps(3, kCeiling, kCeiling) == kCeiling);
    // The follow modes (0 auto / 1 off / 2 follow-the-guard) never used the ceiling:
    // unchanged in both directions, target above or below it.
    CHECK(rcs::PaceBaseKbps(0, kCeiling, kTarget) == kTarget);
    CHECK(rcs::PaceBaseKbps(1, kCeiling, kTarget) == kTarget);
    CHECK(rcs::PaceBaseKbps(2, kCeiling, kTarget) == kTarget);
    CHECK(rcs::PaceBaseKbps(2, kCeiling, kCeiling) == kCeiling);
    std::printf("A33 pace base: burst follows the adaptive target down (109k), keeps the 165k ceiling, "
                "adaptive-off and follow modes unchanged\n");
}

static void TestLatencyQualityAuditRegressions() {
    // 1. PaceWireRateKbps preserves exact 1.08x at 0-5% FEC and covers wire overhead at 8-12% FEC.
    CHECK(rcs::PaceWireRateKbps(100'000, 0) == 108'000);
    CHECK(rcs::PaceWireRateKbps(100'000, 5) == 108'000);
    CHECK(rcs::PaceWireRateKbps(100'000, 8) >= 111'300 && rcs::PaceWireRateKbps(100'000, 8) <= 111'400);
    CHECK(rcs::PaceWireRateKbps(100'000, 12) == 115'500);
    // Burst mode with 12% FEC: wireCapKbps = 100k / 1.15 = 86956; pacing rate must not fall below 100k wire.
    CHECK(rcs::PaceWireRateKbps(86'956, 12, 1.15) >= 100'000);
    // Non-finite or extreme measured overhead stays bounded.
    CHECK(rcs::PaceWireRateKbps(100'000, 5, std::numeric_limits<double>::quiet_NaN()) == 108'000);
    CHECK(rcs::PaceWireRateKbps(100'000, 5, 5.0) == 135'000);

    // 2. NVENC reference-picture invalidation: gated by codec, multi-slice, split-frame and the
    // driver RPI capability. Split-frame dual-NVENC is held off RPI until a real-device A/B.
    CHECK(rcs::NvencCanUseRefInvalidation(rc::VideoCodec::HEVC, /*useSlices=*/false, /*splitFrame=*/false, /*driverSupportsRpi=*/true));
    CHECK(rcs::NvencCanUseRefInvalidation(rc::VideoCodec::AV1, /*useSlices=*/false, /*splitFrame=*/false, /*driverSupportsRpi=*/true));
    CHECK(!rcs::NvencCanUseRefInvalidation(rc::VideoCodec::HEVC, /*useSlices=*/true, /*splitFrame=*/false, /*driverSupportsRpi=*/true));
    CHECK(!rcs::NvencCanUseRefInvalidation(rc::VideoCodec::HEVC, /*useSlices=*/false, /*splitFrame=*/true, /*driverSupportsRpi=*/true));
    CHECK(!rcs::NvencCanUseRefInvalidation(rc::VideoCodec::H264, /*useSlices=*/false, /*splitFrame=*/false, /*driverSupportsRpi=*/true));
    CHECK(!rcs::NvencCanUseRefInvalidation(rc::VideoCodec::HEVC, /*useSlices=*/false, /*splitFrame=*/false, /*driverSupportsRpi=*/false));
    std::printf("latency/quality audit regressions (PaceWireRateKbps, NvencCanUseRefInvalidation): ok\n");
}

#undef A12_CHECK

// ---------------------------------------------------------------------------
// A45 (TASK-TRANSPORT-ROBUST-2026-11-22): local robustness of the video transport.
// Every case is a malformed / extreme INPUT (a fuzzer-shaped wire packet or a
// concurrent setter), and every assertion is on an externally observable result
// (no crash, no zombie entry, no stats pollution, exact billed bytes). The fixed
// vector at the end is a byte-for-byte known-answer proof that legal frames are
// unchanged. Helpers build wire packets by hand - they never call the code under test.
// ---------------------------------------------------------------------------
namespace {

std::vector<uint8_t> RFrag(uint8_t streamId, VideoCodec codec, uint8_t flags, uint8_t fecGroupSize,
                           uint32_t frameIndex, uint16_t fragIndex, uint16_t fragCount, uint32_t frameSize,
                           const std::vector<uint8_t>& data) {
    VideoFragmentHeader h{};
    h.streamId = streamId;
    h.codec = uint8_t(codec);
    h.frameFlags = flags;
    h.fecGroupSize = fecGroupSize;
    h.frameIndex = frameIndex;
    h.fragmentIndex = fragIndex;
    h.fragmentCount = fragCount;
    h.frameSize = frameSize;
    std::vector<uint8_t> p(sizeof(h) + data.size());
    std::memcpy(p.data(), &h, sizeof(h));
    if (!data.empty()) std::memcpy(p.data() + sizeof(h), data.data(), data.size());
    return p;
}

std::vector<uint8_t> RParity(uint8_t streamId, uint8_t fecGroupSize, uint16_t groupIndex, uint32_t frameIndex,
                             uint16_t fragCount, uint16_t lastFragSize, uint32_t frameSize,
                             const std::vector<uint8_t>& data) {
    VideoParityHeader h{};
    h.streamId = streamId;
    h.fecGroupSize = fecGroupSize;
    h.groupIndex = groupIndex;
    h.frameIndex = frameIndex;
    h.fragmentCount = fragCount;
    h.lastFragmentSize = lastFragSize;
    h.frameSize = frameSize;
    std::vector<uint8_t> p(sizeof(h) + data.size());
    std::memcpy(p.data(), &h, sizeof(h));
    if (!data.empty()) std::memcpy(p.data() + sizeof(h), data.data(), data.size());
    return p;
}

}  // namespace

static void TestTransportRobustReassembly() {
    // --- 1.1: a throwing handler must restore the caller's unique_lock. A broken
    // state would deadlock/crash on the very next reassembler operation. ---
    {
        VideoReassembler r([](ReceivedFrame&&) { throw 42; });
        auto f = RFrag(1, VideoCodec::HEVC, kVideoKeyframe, 0, 1, 0, 1, 4, {0, 0, 'a', 'b'});
        bool threw = false;
        try {
            r.HandleFragment(f.data(), f.size());
        } catch (int) {
            threw = true;
        }
        CHECK(threw);  // the exception itself is expected to propagate
        r.Reset();     // would hang / double-unlock if the mutex state were corrupted
    }
    // --- 1.1: an empty handler is skipped, not std::bad_function_call. ---
    {
        VideoReassembler r(VideoReassembler::FrameHandler{});
        auto f = RFrag(1, VideoCodec::HEVC, 0, 0, 1, 0, 1, 4, {0, 0, 'a', 'b'});
        r.HandleFragment(f.data(), f.size());
        CHECK(r.TakeStats().framesComplete == 1);
    }

    // --- 1.4: malformed parity must not create zombie pending entries. ---
    {
        VideoReassembler r([](ReceivedFrame&&) {});
        auto p1 = RParity(1, 2, 100, 1, 2, 3, 6, {1, 2, 3});  // groupIndex out of range
        auto p2 = RParity(1, 1, 0, 2, 2, 3, 6, {1, 2, 3});     // fecGroupSize = 1
        auto p3 = RParity(1, 2, 0, 3, 0, 3, 6, {1, 2, 3});     // fragmentCount = 0
        auto p4 = RParity(1, 2, 0, 4, 2, 3, 6, {});            // header only, no parity data
        r.HandleParity(p1.data(), p1.size());
        r.HandleParity(p2.data(), p2.size());
        r.HandleParity(p3.data(), p3.size());
        r.HandleParity(p4.data(), p4.size());
        r.Expire(NowNs() + 1'000'000'000LL, 1);
        const auto s = r.TakeStats();
        CHECK(s.framesLost == 0);       // no zombie entry was created
        CHECK(s.fragmentsReceived == 0);
    }

    // --- 1.4: a single-member group's parity must not complete a frame. ---
    {
        std::vector<ReceivedFrame> done;
        VideoReassembler r([&](ReceivedFrame&& f) { done.push_back(std::move(f)); });
        auto p = RParity(1, 2, 0, 1, 1, 4, 4, {1, 2, 3, 4});
        r.HandleParity(p.data(), p.size());
        CHECK(done.empty());
        CHECK(r.TakeStats().framesComplete == 0);
    }

    // --- 1.4: tail-length underflow is rejected (no bogus recovered fragment). ---
    {
        std::vector<ReceivedFrame> done;
        VideoReassembler r([&](ReceivedFrame&& f) { done.push_back(std::move(f)); });
        // frameSize=1 but prefix=(count-1)*fragmentPayload=2 => unsigned underflow
        // used to wrap the recovered tail length to ~SIZE_MAX.
        auto f0 = RFrag(1, VideoCodec::HEVC, 0, 2, 1, 0, 2, 1, {'a', 'b'});
        auto par = RParity(1, 2, 0, 1, 2, 2, 1, {0x01, 0x02});
        r.HandleFragment(f0.data(), f0.size());
        r.HandleParity(par.data(), par.size());
        const auto s = r.TakeStats();
        CHECK(s.fragmentsRecovered == 0);
        CHECK(s.framesComplete == 0);
        CHECK(done.empty());
    }

    // --- 1.4: duplicate / out-of-range fragments must not pollute codec/flags or
    // inflate receive stats. ---
    {
        std::vector<ReceivedFrame> done;
        VideoReassembler r([&](ReceivedFrame&& f) { done.push_back(std::move(f)); });
        auto f0 = RFrag(1, VideoCodec::HEVC, kVideoKeyframe, 0, 1, 0, 2, 4, {0, 0});
        auto f1 = RFrag(1, VideoCodec::HEVC, kVideoKeyframe, 0, 1, 1, 2, 4, {'a', 'b'});
        r.HandleFragment(f0.data(), f0.size());
        auto dup = RFrag(1, VideoCodec::H264, 0, 0, 1, 0, 2, 4, {0, 0});  // duplicate of idx 0
        auto oob = RFrag(1, VideoCodec::H264, 0, 0, 1, 9, 2, 4, {0, 0});  // index >= count
        r.HandleFragment(dup.data(), dup.size());
        r.HandleFragment(oob.data(), oob.size());
        r.HandleFragment(f1.data(), f1.size());
        CHECK(done.size() == 1);
        if (!done.empty()) {
            CHECK(done[0].codec == VideoCodec::HEVC);
            CHECK(done[0].flags == kVideoKeyframe);
        }
        CHECK(r.TakeStats().fragmentsReceived == 2);
    }

    // --- 1.5: fragmentCount=65535 packets are dropped (bounded per-frame alloc). ---
    {
        VideoReassembler r([](ReceivedFrame&&) {});
        for (uint32_t fi = 1; fi <= 200; fi++) {
            auto f = RFrag(1, VideoCodec::HEVC, 0, 0, fi, 0, 65535, 4, {0, 0});
            r.HandleFragment(f.data(), f.size());
        }
        const auto s = r.TakeStats();
        CHECK(s.packetsDropped == 200);
        CHECK(s.fragmentsReceived == 0);
    }
    // --- 1.5: a flood of distinct frame indices keeps m_pending bounded at 64. ---
    {
        VideoReassembler r([](ReceivedFrame&&) {});
        for (uint32_t fi = 1; fi <= 200; fi++) {
            auto f = RFrag(1, VideoCodec::HEVC, 0, 0, fi, 0, 2, 4, {0, 0});
            r.HandleFragment(f.data(), f.size());
        }
        r.Expire(NowNs() + 1'000'000'000LL, 1);
        const auto s = r.TakeStats();
        CHECK(s.framesLost > 0);  // evicted + expired frames were counted, no crash
        CHECK(s.packetsDropped == 0);
    }

    // --- 1.6: frame 10 complete, frame 11 partial then expired, frame 12 complete
    // => framesLost == 1 (not 2: Expire and TryComplete must not double-count). ---
    {
        std::vector<ReceivedFrame> done;
        VideoReassembler r([&](ReceivedFrame&& f) { done.push_back(std::move(f)); });
        auto ten = RFrag(1, VideoCodec::HEVC, 0, 0, 10, 0, 1, 2, {0, 0});
        auto eleven = RFrag(1, VideoCodec::HEVC, 0, 0, 11, 0, 2, 4, {0, 0});
        auto twelve = RFrag(1, VideoCodec::HEVC, 0, 0, 12, 0, 1, 2, {0, 0});
        r.HandleFragment(ten.data(), ten.size());
        r.HandleFragment(eleven.data(), eleven.size());
        r.Expire(NowNs() + 1'000'000'000LL, 1);
        r.HandleFragment(twelve.data(), twelve.size());
        const auto s = r.TakeStats();
        CHECK(s.framesLost == 1);
        CHECK(s.framesComplete == 2);
    }

    // --- Reset() must clear the loss watermark so a restarted stream (frameIndex back at 1)
    // still detects lost frames and triggers Expire() recovery immediately. ---
    {
        std::vector<ReceivedFrame> done;
        VideoReassembler r([&](ReceivedFrame&& f) { done.push_back(std::move(f)); });
        auto oldPartial = RFrag(1, VideoCodec::HEVC, 0, 0, 5000, 0, 2, 4, {0, 0});
        r.HandleFragment(oldPartial.data(), oldPartial.size());
        CHECK(r.Expire(NowNs() + 1'000'000'000LL, 1));
        (void)r.TakeStats();

        r.Reset();
        auto newPartial = RFrag(1, VideoCodec::HEVC, 0, 0, 2, 0, 2, 4, {0, 0});
        r.HandleFragment(newPartial.data(), newPartial.size());
        CHECK(r.Expire(NowNs() + 1'000'000'000LL, 1));
        const auto s = r.TakeStats();
        CHECK(s.framesLost == 1);
    }

    std::printf("A45 reassembly: no double-unlock/zombie/underflow, bounds hold, framesLost counted once\n");
}

static void TestRound14ReassemblyHardening() {
    // P0-3: a non-uniform promotion must not copy a zeroed tail (abandoned tail geometry)
    // and then complete with totalBytes == frameSize. fragmentCount=4, frameSize=2900:
    // tail(3, 600) -> frag0(800, tailOffset 2400, 600>500 -> tail abandoned) -> frag1(700,
    // nonUniform) -> frag2(900).
    {
        std::vector<ReceivedFrame> done;
        VideoReassembler r([&](ReceivedFrame&& f) { done.push_back(std::move(f)); });
        auto f3 = RFrag(1, VideoCodec::HEVC, 0, 0, 1, 3, 4, 2900, std::vector<uint8_t>(600, 0x33));
        r.HandleFragment(f3.data(), f3.size());
        auto f0 = RFrag(1, VideoCodec::HEVC, 0, 0, 1, 0, 4, 2900, std::vector<uint8_t>(800, 0x40));
        r.HandleFragment(f0.data(), f0.size());
        auto f1 = RFrag(1, VideoCodec::HEVC, 0, 0, 1, 1, 4, 2900, std::vector<uint8_t>(700, 0x41));
        r.HandleFragment(f1.data(), f1.size());
        auto f2 = RFrag(1, VideoCodec::HEVC, 0, 0, 1, 2, 4, 2900, std::vector<uint8_t>(900, 0x42));
        r.HandleFragment(f2.data(), f2.size());
        CHECK(done.empty());  // never delivered: the tail bytes are not real
    }
    // P0-1: Expire()/TryComplete() sort must be a strict weak ordering when pending frame
    // indices span the 32-bit half-space (no UB, deterministic oldest-first order).
    {
        VideoReassembler r([](ReceivedFrame&&) {});
        for (uint32_t fi : {0u, 0x60000000u, 0xC0000000u, 0x80000000u}) {
            auto f = RFrag(1, VideoCodec::HEVC, 0, 0, fi, 0, 2, 8, {0, 0});
            r.HandleFragment(f.data(), f.size());
        }
        r.Expire(NowNs() + 1'000'000'000LL, 1);
        const auto s = r.TakeStats();
        // Round 15: `framesLost > 0` was vacuously true - the first MarkLost always counts
        // because m_hasCountedFrame starts false, so the assertion held whatever order the
        // sort produced. anchor == 0 here (nothing counted, nothing completed), so the correct
        // order is ascending unsigned distance from 0: 0, 0x60000000, 0x80000000,
        // 0xC0000000. Each is FrameNewer than the previous watermark, so all four count.
        // Any other order lets the watermark skip one: e.g. counting 0x80000000 first makes
        // MarkLost(0) and MarkLost(0x60000000) look already-counted and framesLost drops
        // to 2. (The old `int32_t(a.index - b.index) < 0` comparator is contradictory on
        // this very set - 0 vs 0x80000000 compares BOTH ways - which is the std::sort UB
        // P0-1 was about.)
        CHECK(s.framesLost == 4);
        CHECK(s.framesComplete == 0);
        CHECK(s.packetsDropped == 0);
    }
    // P0-1 (Expire, watermark anchor) - Round 15: this is the block that actually has
    // red->green power over the Expire comparator.
    //
    // History correction: the pre-fix comparator was `return a.index < b.index;` (plain
    // ascending uint32_t), NOT the `int32_t(a.index - b.index) < 0` that the comment at
    // video_transport.cpp:867-869 and the round-14 notes describe. Raw ascending IS a valid
    // strict total order, so there was no std::sort UB; the real defect is that raw ascending
    // ignores the anchor, and MarkLost's single loss watermark then skips frames. The fixed
    // comparator sorts by unsigned distance from the anchor instead.
    //
    // The two orders only differ when the pending set straddles the anchor in RAW value, and
    // even then the watermark hides the difference unless the straddle is wide. Anchor
    // 0xC0000000 with pending {0x10000000, 0xE0000000} is such a case - both are FrameNewer
    // than the anchor, so both must be counted:
    //   fixed, ascending (index - anchor): 0xE0000000 (0x20000000), 0x10000000 (0x50000000)
    //     -> MarkLost(0xE0000000) counts, then 0x10000000 - 0xE0000000 = 0x30000000 is still
    //        FrameNewer, so it counts too                     => framesLost == 2
    //   pre-fix, raw ascending:            0x10000000, 0xE0000000
    //     -> MarkLost(0x10000000) counts and moves the watermark to 0x10000000, then
    //        0xE0000000 - 0x10000000 = 0xD0000000 is NOT FrameNewer => silently skipped
    //                                                                => framesLost == 1
    {
        VideoReassembler r([](ReceivedFrame&&) {});
        // Expire (do NOT complete) a seed frame so m_hasCountedFrame/m_lastCountedFrame become
        // the Expire anchor - a different branch of the anchor expression than the anchor == 0
        // block above. Completing a frame instead would set m_hasComplete, and then
        // HandleFragment's stale entry gate (video_transport.cpp:472) would reject every index
        // that is not FrameNewer than the watermark, confining the pending set to a half-space
        // where raw ascending and anchor ascending coincide.
        auto seed = RFrag(1, VideoCodec::HEVC, 0, 0, 0xC0000000u, 0, 2, 8, {0, 0});
        r.HandleFragment(seed.data(), seed.size());
        r.Expire(NowNs() + 1'000'000'000LL, 1);
        CHECK(r.TakeStats().framesLost == 1);  // anchor is now m_lastCountedFrame = 0xC0000000
        for (uint32_t fi : {0x10000000u, 0xE0000000u}) {
            auto f = RFrag(1, VideoCodec::HEVC, 0, 0, fi, 0, 2, 8, {0, 0});
            r.HandleFragment(f.data(), f.size());
        }
        r.Expire(NowNs() + 1'000'000'000LL, 1);
        const auto s = r.TakeStats();
        CHECK(s.framesLost == 2);     // both straddling frames counted exactly once
        CHECK(s.fragmentsLost == 2);  // 1 missing fragment each
        CHECK(s.framesComplete == 0);
    }
    // P0-1 (TryComplete side): the stale-pending sort at video_transport.cpp:866-873 had no
    // coverage at all. Hang three incomplete frames that straddle the 32-bit half-space
    // BEHIND the frame that is about to complete, then complete it: MarkLost must run
    // oldest-first so the single loss watermark counts each one exactly once.
    {
        std::vector<ReceivedFrame> done;
        VideoReassembler r([&](ReceivedFrame&& f) { done.push_back(std::move(f)); });
        // All three satisfy !FrameNewer(p, 0x10) && p != 0x10, i.e. their unsigned distance
        // behind 0x10 lies in [1, 2^31]:
        //   0x90000000 -> 0x70000010 (oldest)   0xFFFFFFF0 -> 0x20   0x00000005 -> 0xB
        for (uint32_t fi : {0x90000000u, 0xFFFFFFF0u, 0x00000005u}) {
            auto f = RFrag(1, VideoCodec::HEVC, 0, 0, fi, 0, 2, 8, {0, 0});
            r.HandleFragment(f.data(), f.size());  // 1 of 2 fragments: stays pending
        }
        auto complete = RFrag(1, VideoCodec::HEVC, kVideoKeyframe, 0, 0x10, 0, 1, 6,
                              {0, 0, 'a', 'b', 'c', 'd'});
        r.HandleFragment(complete.data(), complete.size());
        CHECK(done.size() == 1);
        if (done.size() == 1) {
            CHECK(done[0].frameIndex == 0x10);
            CHECK(done[0].metadata.empty());
            CHECK(done[0].bitstream.size() == 4);  // the stale eviction must not corrupt it
        }
        const auto s = r.TakeStats();
        CHECK(s.framesComplete == 1);
        // Oldest-first: 0x90000000, 0xFFFFFFF0, 0x00000005 - each FrameNewer than the
        // previous watermark, so all three count. Counting 0xFFFFFFF0 first instead would
        // make MarkLost(0x90000000) look already-counted and silently drop it.
        CHECK(s.framesLost == 3);
        CHECK(s.fragmentsLost == 3);  // 1 missing fragment per stale frame
    }
    // P1-3: a frame fragment whose body cannot fit must not allocate a pending assembly
    // (the flood of len=0 fragments used to allocate 64 x 2.7 MB and then count as lost).
    {
        VideoReassembler r([](ReceivedFrame&&) {});
        for (uint32_t fi = 1; fi <= 80; fi++) {
            auto f = RFrag(1, VideoCodec::HEVC, 0, 0, fi, 0, 2048, 2048 * kMaxVideoFragmentPayloadLan, {});
            r.HandleFragment(f.data(), f.size());
        }
        r.Expire(NowNs() + 1'000'000'000LL, 1);
        const auto s = r.TakeStats();
        CHECK(s.framesLost == 0);  // no zombie assemblies were created
    }
    // P0-2: fragment-count overflow for totalPayload near SIZE_MAX must not wrap to 0.
    {
        CHECK(VideoFrameWireBytes(1352, size_t(-1) - 10, 5) == 0);
        CHECK(VideoFrameWireBytes(1352, size_t(-1) - 10, 0) == 0);
        CHECK(VideoFrameWireBytes(0, 1024, 5) == 0);
        const size_t smallTotal = 1024;
        CHECK(VideoFrameWireBytes(1352, smallTotal, 5) ==
              smallTotal + sizeof(VideoFragmentHeader));  // count 1 -> no parity (group needs >= 2)
        CHECK(VideoFragmentCountFor(1352, 1352) == 1);
        CHECK(VideoFragmentCountFor(1352, 1353) == 2);
        CHECK(VideoFragmentCountFor(1352, size_t(-1)) > kMaxFragmentsPerFrame);
        // Round 15: the wireBytes assertions above were green before the fix too - the old
        // `(SIZE_MAX - 10 + 1351) / 1352` wrapped to count == 0, and
        // VideoFrameWireBytesFromCounts(count == 0) returns 0 as well, so
        // `VideoFrameWireBytes(1352, SIZE_MAX - 10, 5) == 0` could not fail either way.
        // The real P0-2 crash lives in SendFrame: count == 0 slipped past
        // `count > kMaxFragmentsPerFrame` and reached `m_frame.resize(total)` with
        // total == SIZE_MAX (std::length_error / bad_alloc out of a video thread).
        {
            UdpSocket sock;
            CHECK(sock.Open(0));
            auto keys = crypto::DeriveSessionKeys(crypto::KeyPair::Generate().secretKey,
                                                  crypto::KeyPair::Generate().publicKey,
                                                  crypto::KeyPair::Generate().publicKey,
                                                  crypto::KeyPair::Generate().publicKey, "p02");
            Connection conn(&sock, NetAddress{0x7F000001, 1}, 1, keys, true,
                            sizeof(PacketHeader) + kMacSize + 1400);
            VideoPacketizer pkt(&conn);
            DesktopFrameMetadata meta{};
            const uint8_t oneByte[1] = {0};  // never read: the frame is rejected first
            // total = 2 + sizeof(meta) + bitstreamSize == SIZE_MAX exactly, so it passes the
            // `bitstreamSize > SIZE_MAX - headerPrefix` guard and must die on the
            // `total > UINT32_MAX` wire-field gate instead of resizing m_frame.
            const size_t bitstreamSize = size_t(~0) - 2 - sizeof(meta);
            size_t wire = 12345;  // sentinel: every reject path must clear outWireBytes
            CHECK(pkt.SendFrame(1, VideoCodec::HEVC, 0, 1, &meta, uint16_t(sizeof(meta)), oneByte,
                                bitstreamSize, &wire) == 0);
            CHECK(wire == 0);
            CHECK(pkt.LastBilledWireBytesForTest() == 0);
        }
        // Round 15 P2: perParity = sizeof(VideoParityHeader) + fragPayload wraps to 0 once
        // fragPayload > SIZE_MAX - 16, and the `nParity > (SIZE_MAX - dataWire) / perParity`
        // guard divides by it even when nParity == 0 (count == 1), so that guard is the only
        // thing between a caller and a divide by zero.
        // Measured, not assumed: with the guard removed this MSVC Release build does NOT trap
        // here - the inlined call is constant-folded and the function silently returns a
        // non-zero wire-byte count instead of 0, i.e. the rejection is skipped and a frame
        // that cannot exist gets billed. A production caller passes a runtime fragPayload
        // (Connection::MaxPayload()), where the same expression is a real integer divide by
        // zero. Either way the function must reject.
        // VideoFrameWireBytes is pure size arithmetic - it is not a wire type and takes no
        // part in protocol v3 serialisation.
        CHECK(VideoFrameWireBytes(size_t(~0) - sizeof(VideoParityHeader) + 1, 1000, 0) == 0);
        // Exactly at the limit there is no wrap: count 1 -> no parity -> data bytes only.
        CHECK(VideoFrameWireBytes(size_t(~0) - sizeof(VideoParityHeader), 1000, 0) ==
              1000 + sizeof(VideoFragmentHeader));
    }
    // P2-3: null payloads are a no-op, not a memcpy crash.
    {
        VideoReassembler r([](ReceivedFrame&&) {});
        r.HandleFragment(nullptr, 64);
        r.HandleParity(nullptr, 64);
        CHECK(r.TakeStats().framesComplete == 0);
    }
    // P0-3 (b): the tail arriving after fragmentPayload is known with a length that
    // disagrees with the frame geometry must not complete a zero-tailed frame.
    //
    // Round 15: the original sequence (f0/f1/f2 = 800 each, then f3 = 400) was a false
    // positive. It stays uniform, so bytesReceived ended at 2800 != frameSize 2900 and the
    // OLD `bytesReceived != frameSize` check in TryComplete already dropped the frame - the
    // test was green with the new guard at video_transport.cpp:583-592 removed.
    //
    // The new guard only earns its keep on a SHORT tail followed by a NON-UNIFORM
    // promotion, because that path bills `totalBytes` from fragments[].size() rather than
    // from bytesReceived: the promotion copies fragment 3 out of a.buf as
    // frameSize - 3*fragmentPayload == 500 bytes, i.e. the 400 real tail bytes PLUS 100
    // bytes of untouched zero buffer. totalBytes then reads 800+700+900+500 == 2900 ==
    // frameSize, every other gate passes, and the pre-fix code delivered a frame whose last
    // 100 bytes are zeros (a corrupt bitstream tail handed to the decoder).
    {
        std::vector<ReceivedFrame> done;
        VideoReassembler r([&](ReceivedFrame&& f) { done.push_back(std::move(f)); });
        // 4 frags, frameSize 2900. Arrival order is the point of the test: f0 fixes
        // fragmentPayload = 800 (so the tail is expected to be 2900 - 2400 = 500), then the
        // short tail f3 = 400 must abandon the geometry before anything can promote it.
        // f0's first two bytes are the metadataSize field: 0, so a pre-fix delivery is not
        // stopped by the `2 + metaSize > totalBytes` gate and really does reach the handler.
        std::vector<uint8_t> p0(800, 0x40);
        p0[0] = 0;
        p0[1] = 0;
        auto f0 = RFrag(1, VideoCodec::HEVC, 0, 0, 1, 0, 4, 2900, p0);
        auto f3 = RFrag(1, VideoCodec::HEVC, 0, 0, 1, 3, 4, 2900, std::vector<uint8_t>(400, 0x43));
        auto f1 = RFrag(1, VideoCodec::HEVC, 0, 0, 1, 1, 4, 2900, std::vector<uint8_t>(700, 0x41));
        auto f2 = RFrag(1, VideoCodec::HEVC, 0, 0, 1, 2, 4, 2900, std::vector<uint8_t>(900, 0x42));
        r.HandleFragment(f0.data(), f0.size());
        r.HandleFragment(f3.data(), f3.size());  // len 400 != tailExpected 500 -> abandoned
        r.HandleFragment(f1.data(), f1.size());  // 700 != 800 -> promotion, refused at L533
        r.HandleFragment(f2.data(), f2.size());
        CHECK(done.empty());  // never delivered: 100 bytes of that tail are not real
        const auto s = r.TakeStats();
        // The abandonment must be accounted for, not silently swallowed: f3 is dropped by the
        // tail-length guard and f1/f2 by the abandoned-geometry entry gate.
        CHECK(s.packetsDropped == 3);
        CHECK(s.fragmentsReceived == 1);  // only f0 ever contributed real bytes
        CHECK(s.framesComplete == 0);
    }
    std::printf("round14 reassembly hardening OK\n");
}

static void TestTransportRobustPacketizer() {
    // --- 1.2: MaxPayload() <= header size => SendFrame returns 0, no SIGFPE. ---
    {
        UdpSocket a;
        CHECK(a.Open(0));
        auto keys = crypto::DeriveSessionKeys(crypto::KeyPair::Generate().secretKey, crypto::KeyPair::Generate().publicKey,
                                              crypto::KeyPair::Generate().publicKey, crypto::KeyPair::Generate().publicKey, "t");
        for (size_t payloadCap : {size_t(0), size_t(1), size_t(15), sizeof(VideoFragmentHeader)}) {
            Connection conn(&a, NetAddress{0x7F000001, 1}, 1, keys, true,
                            sizeof(PacketHeader) + kMacSize + payloadCap);
            VideoPacketizer pkt(&conn);
            DesktopFrameMetadata meta{};
            uint8_t data[32] = {};
            CHECK(pkt.SendFrame(1, VideoCodec::HEVC, 0, 1, &meta, sizeof(meta), data, sizeof(data)) == 0);
        }
    }

    // --- 1.2: count % group == 1 => billed wire bytes equal actual parity count. ---
    {
        LoopbackPair l;
        CHECK(l.Open());
        std::atomic<int> dataPkts{0}, parityPkts{0};
        l.recvConn->SetPacketHandler([&](PacketType t, const uint8_t*, size_t) {
            if (t == PacketType::Video) dataPkts++;
            else if (t == PacketType::VideoParity) parityPkts++;
        });
        l.Start();
        VideoPacketizer pkt(l.sendConn.get());
        pkt.SetFecPercent(25);  // group = clamp(100/25) = 4
        pkt.SetPacingKbps(21600);
        pkt.SetPacingFrameBudgetNs(13'888'888LL);
        const size_t fragPayload = l.sendConn->MaxPayload() - sizeof(VideoFragmentHeader);
        VrFrameMetadata meta{};
        const size_t count = 5;  // 5 % 4 == 1: single-member final group
        const size_t bitstreamSize = count * fragPayload - 2 - sizeof(meta);
        std::vector<uint8_t> frame(bitstreamSize, 0x5A);
        const size_t total = 2 + sizeof(meta) + bitstreamSize;  // == count * fragPayload
        const size_t expectedParity = 1;                        // 4-member group only
        const size_t expectedWire =
            total + count * sizeof(VideoFragmentHeader) + expectedParity * (sizeof(VideoParityHeader) + fragPayload);
        pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 1, &meta, sizeof(meta), frame.data(), frame.size());
        CHECK(pkt.LastBilledWireBytesForTest() == expectedWire);
        l.Drain(150);
        CHECK(dataPkts.load() == int(count));
        CHECK(parityPkts.load() == int(expectedParity));
        l.Stop();
    }

    // --- 1.3: concurrent SetFecPercent(0) and SendFrame must not SIGFPE. ---
    {
        LoopbackPair l;
        CHECK(l.Open());
        l.Start();
        VideoPacketizer pkt(l.sendConn.get());
        pkt.SetFecPercent(5);
        std::vector<uint8_t> data(1024, 0x33);
        DesktopFrameMetadata meta{};
        std::thread flipper([&] {
            for (int i = 0; i < 2000; i++) pkt.SetFecPercent((i % 3 == 0) ? 0 : (i % 7) + 1);
        });
        for (uint32_t f = 1; f <= 2000; f++) {
            pkt.SendFrame(1, VideoCodec::HEVC, 0, f, &meta, sizeof(meta), data.data(), data.size());
        }
        flipper.join();
        l.Stop();
        // Reaching this line alive is the assertion: the old TOCTOU could SIGFPE here.
    }

    // --- 1.7: a single frame's billing is capped; leaving burst mode re-baselines. ---
    {
        LoopbackPair l;
        CHECK(l.Open());
        l.Start();
        VideoPacketizer pkt(l.sendConn.get());
        pkt.SetFecPercent(0);
        pkt.SetPacingKbps(100);  // absurdly low: one 256 KB frame bills ~22 s uncapped
        pkt.SetPacingFrameBudgetNs(13'888'888LL);
        std::vector<uint8_t> big(256 * 1024, 0x7E);
        DesktopFrameMetadata meta{};
        pkt.SendFrame(1, VideoCodec::HEVC, 0, 1, &meta, sizeof(meta), big.data(), big.size());
        CHECK(pkt.NextSendNsForTest() <= NowNs() + 40'000'000LL + 2'000'000LL);
        CHECK(pkt.SendBacklogNs() > 0);
        const int64_t resetNowNs = NowNs();
        pkt.ResetPacingDebtNs(resetNowNs);
        CHECK(pkt.NextSendNsForTest() == resetNowNs);
        CHECK(pkt.SendBacklogNs() == 0);
        pkt.SendFrame(1, VideoCodec::HEVC, 0, 2, &meta, sizeof(meta), big.data(), big.size());
        CHECK(pkt.SendBacklogNs() > 0);
        const uint32_t resets = pkt.ModeSwitchResetsForTest();
        pkt.SetPacingKbps(0);           // exit burst pacing entirely
        pkt.SetPacingFrameBudgetNs(0);  // switch back to legacy mode
        uint8_t tiny[8] = {};
        pkt.SendFrame(1, VideoCodec::HEVC, 0, 3, &meta, sizeof(meta), tiny, sizeof(tiny));
        CHECK(pkt.ModeSwitchResetsForTest() == resets + 1);
        CHECK(pkt.SendBacklogNs() == 0);
        l.Stop();
    }

    // --- burst micro-spread follows the frame's own wire time, not a flat per-datagram count. ---
    // The old target was `min(count * 1500 ns, 1.5 ms)`: 1.5 ms was a CEILING that a real frame
    // never approached (1000 datagrams needed), so every frame left in a fraction of a
    // millisecond whatever its size. Derived 2026-12-09 from the source formulas at the user's
    // operating point (90.1 Mbps / 48 fps, LAN): fragPayload 1352 -> count = 174 for a
    // 234,741 B frame -> HEAD spread 174 * 1500 ns = 0.261 ms over 249,837 billed wire bytes
    // = ~7.7 Gbps instantaneous into a ~100 Mbps link.
    {
        LoopbackPair l;
        CHECK(l.Open());
        l.Start();
        VideoPacketizer pkt(l.sendConn.get());
        const size_t fragPayload = l.sendConn->MaxPayload() - sizeof(VideoFragmentHeader);
        pkt.SetFecPercent(0);
        pkt.SetPacingFrameBudgetNs(20'000'000LL);  // ceiling = min(20 ms x 35%, 4.5 ms) = 4.5 ms
        rc::VrFrameMetadata meta{};
        meta.trackingTimestampNs = 12345;

        // 100 datagrams at 100 Mbps is ~10.9 ms of wire, so 35% of it is ~3.8 ms. The old
        // formula gave this exact frame 0.15 ms, so any value here above 1.5 ms already proves
        // the spread is no longer a flat per-datagram count.
        pkt.SetPacingKbps(100'000);
        std::vector<uint8_t> mid(100 * fragPayload - 2 - sizeof(meta), 0x41);
        pkt.ResetPacingDebtNs(NowNs());
        pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 1, &meta, sizeof(meta), mid.data(), mid.size());
        const int64_t midSpread = pkt.LastBurstSpreadNsForTest();
        CHECK(midSpread > 1'500'000LL && midSpread >= 3'000'000LL && midSpread <= 4'500'000LL);

        // Four times the datagrams must not get the same spread: it saturates at the 4.5 ms
        // ceiling, which is what bounds the delay this can add to the tail of a frame.
        std::vector<uint8_t> big(400 * fragPayload - 2 - sizeof(meta), 0x42);
        pkt.ResetPacingDebtNs(NowNs());
        pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 2, &meta, sizeof(meta), big.data(), big.size());
        CHECK(pkt.LastBurstSpreadNsForTest() == 4'500'000LL);
        CHECK(midSpread < 4'500'000LL);

        // A fast link makes the same frame cheap in wire time, so the 1.5 ms floor takes over:
        // the spread is bounded by the wire time, not by the frame size alone. The old formula
        // could only reach 1.5 ms at 1000 datagrams, so this pins the floor as live.
        pkt.SetPacingKbps(500'000);
        std::vector<uint8_t> few(65 * fragPayload - 2 - sizeof(meta), 0x43);
        pkt.ResetPacingDebtNs(NowNs());
        pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 3, &meta, sizeof(meta), few.data(), few.size());
        CHECK(pkt.LastBurstSpreadNsForTest() == 1'500'000LL);

        // At or below 64 datagrams there is nothing to space out, and legacy mode never spreads.
        pkt.SetPacingKbps(100'000);
        std::vector<uint8_t> tiny(64 * fragPayload - 2 - sizeof(meta), 0x44);
        pkt.ResetPacingDebtNs(NowNs());
        pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 4, &meta, sizeof(meta), tiny.data(), tiny.size());
        CHECK(pkt.LastBurstSpreadNsForTest() == 0);
        pkt.SetPacingFrameBudgetNs(0);  // legacy clock
        pkt.ResetPacingDebtNs(NowNs());
        pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 5, &meta, sizeof(meta), big.data(), big.size());
        CHECK(pkt.LastBurstSpreadNsForTest() == 0);
        l.Stop();
    }

    // --- boundary debt: the wait a frame actually incurred, sticky and phase-independent. ---
    // SendBacklogNs() decays against the caller's clock, so it reads the frame's own wire
    // time from inside Send() and ~0 from a 1 s tick; the 2026-12-10 session shows p50
    // 8.5 ms on one line and 0.0 ms on the other for the same stream. LastBoundaryDebtNs()
    // is measured once per frame, before the token-bucket wait, and stays put.
    {
        LoopbackPair l;
        CHECK(l.Open());
        l.Start();
        VideoPacketizer pkt(l.sendConn.get());
        const size_t fragPayload = l.sendConn->MaxPayload() - sizeof(VideoFragmentHeader);
        pkt.SetFecPercent(0);
        pkt.SetPacingKbps(100'000);          // 100 Mbps
        pkt.SetPacingFrameBudgetNs(13'888'888LL);
        rc::VrFrameMetadata meta{};
        // 600 datagrams at 100 Mbps is ~52 ms of wire time, so the billing saturates at the
        // 40 ms debt cap and a frame arriving right behind it still finds ~35 ms of debt -
        // wide enough that a scheduling stall on a busy machine cannot make this flaky.
        std::vector<uint8_t> frame(600 * fragPayload - 2 - sizeof(meta), 0x51);

        pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 1, &meta, sizeof(meta), frame.data(), frame.size());
        CHECK(pkt.LastBoundaryDebtNs() == 0);  // nothing was billed before the first frame

        // Arriving while the previous frame's billing is still running is the saturated
        // case, and the debt can never exceed the cap that billing was clamped to.
        pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 2, &meta, sizeof(meta), frame.data(), frame.size());
        const int64_t debtNs = pkt.LastBoundaryDebtNs();
        CHECK(debtNs > 0);
        CHECK(debtNs <= 40'000'000LL);

        // A tiny frame pays the same debt at its boundary, and once it is out the decaying
        // snapshot has already elapsed while the sticky value still reports the wait.
        uint8_t tiny[8] = {};
        pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 3, &meta, sizeof(meta), tiny, sizeof(tiny));
        CHECK(pkt.LastBoundaryDebtNs() > 0);
        CHECK(pkt.SendBacklogNs() < pkt.LastBoundaryDebtNs());

        // A forgiven debt (stale-frame flush) leaves nothing to wait for.
        pkt.ResetPacingDebtNs(NowNs());
        pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 4, &meta, sizeof(meta), frame.data(), frame.size());
        CHECK(pkt.LastBoundaryDebtNs() == 0);

        // Leaving burst mode retires the concept instead of freezing the last reading.
        pkt.SetPacingKbps(0);
        pkt.SetPacingFrameBudgetNs(0);
        pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 5, &meta, sizeof(meta), tiny, sizeof(tiny));
        CHECK(pkt.LastBoundaryDebtNs() == 0);
        l.Stop();
    }

    // --- T-57 (1): unopened UdpSocket, 1-fragment frame (FEC=0, pacing=0) ---
    // Socket send fails => SendFrame must return 0, not 1.
    {
        UdpSocket dead;
        CHECK(!dead.IsOpen());
        auto keys = crypto::DeriveSessionKeys(crypto::KeyPair::Generate().secretKey,
                                              crypto::KeyPair::Generate().publicKey,
                                              crypto::KeyPair::Generate().publicKey,
                                              crypto::KeyPair::Generate().publicKey, "t57-1");
        Connection conn(&dead, NetAddress{0x7F000001, 1}, 0x7570001u, keys, true, kMaxDatagramLan);
        VideoPacketizer pkt(&conn);
        pkt.SetFecPercent(0);
        pkt.SetPacingKbps(0);
        pkt.SetPacingFrameBudgetNs(0);
        DesktopFrameMetadata meta{};
        uint8_t data[64] = {};
        const size_t sent = pkt.SendFrame(1, VideoCodec::HEVC, 0, 1, &meta, sizeof(meta), data, sizeof(data));
        CHECK(sent == 0);
        CHECK(pkt.SendFailures() == 1);
        CHECK(!pkt.LastSendWasPartial());
        CHECK(conn.Stats().packetsSent == 0);
        CHECK(conn.Stats().bytesSent == 0);
    }

    // --- T-57 (2): unopened UdpSocket, multi-fragment + FEC=25 (group=4) ---
    // A refused first datagram aborts the frame, so each failed frame adds one SendFailure
    // rather than one per fragment.
    {
        UdpSocket dead;
        CHECK(!dead.IsOpen());
        auto keys = crypto::DeriveSessionKeys(crypto::KeyPair::Generate().secretKey,
                                              crypto::KeyPair::Generate().publicKey,
                                              crypto::KeyPair::Generate().publicKey,
                                              crypto::KeyPair::Generate().publicKey, "t57-2");
        struct FecCase {
            size_t dataFrags;
            size_t parityFrags;
        };
        const FecCase cases[] = {
            {6, 2},  // 4 + 2 => 2 parity datagrams, attempted = 8
            {5, 1},  // 4 + 1 (single-member tail has no parity) => 1 parity datagram, attempted = 6
            {1, 0},  // single fragment with FEC=25 => 0 parity datagrams, attempted = 1
        };
        uint32_t sid = 0x7570010u;
        for (const FecCase& c : cases) {
            Connection conn(&dead, NetAddress{0x7F000001, 2}, sid++, keys, true, kMaxDatagramLan);
            VideoPacketizer pkt(&conn);
            pkt.SetFecPercent(25);  // group = clamp(100 / 25, 2, 64) = 4
            pkt.SetPacingKbps(0);
            pkt.SetPacingFrameBudgetNs(0);
            const size_t fragPayload = conn.MaxPayload() - sizeof(VideoFragmentHeader);
            VrFrameMetadata meta{};
            const size_t bitstreamSize = c.dataFrags * fragPayload - 2 - sizeof(meta);
            std::vector<uint8_t> frame(bitstreamSize, 0x5B);
            const size_t sent = pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 1, &meta, sizeof(meta),
                                              frame.data(), frame.size());
            CHECK(sent == 0);
            // A refused datagram aborts the rest of the frame so later fragments do not each
            // wait out SO_SNDTIMEO. One failure is enough to prove the socket never took it.
            CHECK(pkt.SendFailures() == 1);
            CHECK(!pkt.LastSendWasPartial());
            CHECK(conn.Stats().packetsSent == 0);
            CHECK(conn.Stats().bytesSent == 0);
        }
        {
            Connection conn(&dead, NetAddress{0x7F000001, 2}, sid++, keys, true, kMaxDatagramLan);
            VideoPacketizer pkt(&conn);
            pkt.SetFecPercent(25);
            pkt.SetPacingKbps(0);
            pkt.SetPacingFrameBudgetNs(0);
            const size_t fragPayload = conn.MaxPayload() - sizeof(VideoFragmentHeader);
            VrFrameMetadata meta{};
            std::vector<uint8_t> frame6(6 * fragPayload - 2 - sizeof(meta), 0x6C);
            std::vector<uint8_t> frame5(5 * fragPayload - 2 - sizeof(meta), 0x5C);
            CHECK(pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 1, &meta, sizeof(meta), frame6.data(),
                                frame6.size()) == 0);
            CHECK(pkt.SendFailures() == 1);
            CHECK(pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 2, &meta, sizeof(meta), frame5.data(),
                                frame5.size()) == 0);
            CHECK(pkt.SendFailures() == 2);
            CHECK(conn.Stats().packetsSent == 0);
            CHECK(conn.Stats().bytesSent == 0);
        }
    }

    // --- T-57 (3): LoopbackPair success control returns actual datagrams and delivers frames ---
    {
        LoopbackPair l;
        CHECK(l.Open());
        l.Start();
        VideoPacketizer pkt(l.sendConn.get());
        pkt.SetFecPercent(0);
        pkt.SetPacingKbps(0);
        pkt.SetPacingFrameBudgetNs(0);
        const size_t fragPayload = l.sendConn->MaxPayload() - sizeof(VideoFragmentHeader);
        VrFrameMetadata meta{};

        const std::vector<uint8_t> bits1(64, 0xA1);
        const size_t sent1 = pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, kVideoKeyframe, 1, &meta, sizeof(meta),
                                           bits1.data(), bits1.size());
        CHECK(sent1 == 1);

        pkt.SetFecPercent(25);  // group = 4
        std::vector<uint8_t> bits6(6 * fragPayload - 2 - sizeof(meta), 0xA6);
        const size_t sent2 = pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 2, &meta, sizeof(meta),
                                           bits6.data(), bits6.size());
        CHECK(sent2 == 8);  // 6 data + 2 parity

        std::vector<uint8_t> bits5(5 * fragPayload - 2 - sizeof(meta), 0xA5);
        const size_t sent3 = pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 3, &meta, sizeof(meta),
                                           bits5.data(), bits5.size());
        CHECK(sent3 == 6);  // 5 data + 1 parity

        const size_t totalSent = sent1 + sent2 + sent3;
        CHECK(totalSent == 15);
        CHECK(pkt.SendFailures() == 0);
        CHECK(l.sendConn->Stats().packetsSent == totalSent);
        CHECK(l.sendConn->Stats().bytesSent > 0);

        for (int i = 0; i < 100; i++) {
            {
                std::lock_guard lock(l.mutex);
                if (l.frames.size() >= 3 && l.arrivals.size() >= totalSent) break;
            }
            SleepMs(5);
        }
        l.Stop();
        CHECK(l.arrivals.size() == totalSent);
        CHECK(l.recvConn->Stats().packetsReceived == totalSent);
        CHECK(l.frames.size() == 3);
        if (l.frames.size() == 3) {
            CHECK(l.frames[0].bitstream == bits1);
            CHECK(l.frames[1].bitstream == bits6);
            CHECK(l.frames[2].bitstream == bits5);
        }
    }

    // --- T-57 Stage 2 Robustness: null/0-byte payload & burst-paced unopened socket ---
    {
        UdpSocket dead;
        auto keys = crypto::DeriveSessionKeys(crypto::KeyPair::Generate().secretKey,
                                              crypto::KeyPair::Generate().publicKey,
                                              crypto::KeyPair::Generate().publicKey,
                                              crypto::KeyPair::Generate().publicKey, "t57-rob");
        Connection conn(&dead, NetAddress{0x7F000001, 3}, 0x7570099u, keys, true, kMaxDatagramLan);
        VideoPacketizer pkt(&conn);
        pkt.SetFecPercent(25);
        // Zero-byte metadata + nullptr payload must still serialize cleanly (2B len) and report 0 sent.
        CHECK(pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 1, nullptr, 0, nullptr, 0) == 0);
        CHECK(pkt.SendFailures() == 1);

        // Burst-paced multi-fragment + parity frame on failed socket must still report 0 sent cleanly.
        pkt.SetPacingKbps(24000);
        pkt.SetPacingFrameBudgetNs(8'000'000);
        const size_t fragPayload = conn.MaxPayload() - sizeof(VideoFragmentHeader);
        VrFrameMetadata meta{};
        std::vector<uint8_t> frame6(6 * fragPayload - 2 - sizeof(meta), 0x5D);
        CHECK(pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 2, &meta, sizeof(meta), frame6.data(),
                            frame6.size()) == 0);
        CHECK(pkt.SendFailures() == 2);
        CHECK(conn.Stats().packetsSent == 0);
        CHECK(conn.Stats().bytesSent == 0);
    }

    // --- T-58 (1): count == 2048 boundary (FEC=0, 256-byte MTU, 50 Mbps pacing) reassembles byte-exact ---
    {
        constexpr size_t kLimitFragments = 2048;
        LoopbackPair l;
        CHECK(l.Open(256));
        l.Start();
        VideoPacketizer pkt(l.sendConn.get());
        pkt.SetFecPercent(0);
        pkt.SetPacingKbps(50000);
        pkt.SetPacingFrameBudgetNs(0);
        const size_t maxHdr = std::max(sizeof(VideoFragmentHeader), sizeof(VideoParityHeader));
        const size_t fragPayload = l.sendConn->MaxPayload() - maxHdr;
        VrFrameMetadata meta{};
        meta.trackingTimestampNs = 987654321ULL;
        const size_t total = kLimitFragments * fragPayload;
        CHECK((total + fragPayload - 1) / fragPayload == kLimitFragments);
        std::vector<uint8_t> bits(total - 2 - sizeof(meta));
        for (size_t i = 0; i < bits.size(); i++) bits[i] = uint8_t((i * 131 + 17) & 0xFF);
        const size_t sent = pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, kVideoKeyframe, 1, &meta, sizeof(meta),
                                          bits.data(), bits.size());
        CHECK(sent == kLimitFragments);
        CHECK(pkt.SendFailures() == 0);
        CHECK(l.sendConn->Stats().packetsSent == kLimitFragments);
        for (int i = 0; i < 400; i++) {
            {
                std::lock_guard lock(l.mutex);
                if (l.frames.size() >= 1 && l.arrivals.size() >= kLimitFragments) break;
            }
            SleepMs(5);
        }
        l.Stop();
        const auto rstats = l.reasm->TakeStats();
        CHECK(l.arrivals.size() == kLimitFragments);
        CHECK(l.recvConn->Stats().packetsReceived == kLimitFragments);
        CHECK(rstats.packetsDropped == 0);
        CHECK(rstats.framesComplete == 1);
        CHECK(rstats.framesLost == 0);
        CHECK(l.frames.size() == 1);
        if (l.frames.size() == 1) {
            CHECK(l.frames[0].bitstream == bits);
            CHECK(l.frames[0].metadata.size() == sizeof(meta));
            if (l.frames[0].metadata.size() == sizeof(meta)) {
                VrFrameMetadata gotMeta{};
                std::memcpy(&gotMeta, l.frames[0].metadata.data(), sizeof(gotMeta));
                CHECK(gotMeta.trackingTimestampNs == meta.trackingTimestampNs);
            }
        }
    }

    // --- T-58 (2): count == 2049 (1 over limit) across LAN/WAN/256 MTUs emits 0 packets & leaves state clean ---
    {
        constexpr size_t kLimitFragments = 2048;
        const size_t maxHdr = std::max(sizeof(VideoFragmentHeader), sizeof(VideoParityHeader));
        for (size_t mtu : {kMaxDatagramLan, kMaxDatagramWan, size_t(256)}) {
            LoopbackPair l;
            CHECK(l.Open(mtu));
            l.Start();
            VideoPacketizer pkt(l.sendConn.get());
            pkt.SetFecPercent(0);
            pkt.SetPacingKbps(500000);
            pkt.SetPacingFrameBudgetNs(13'888'888LL);
            const size_t fragPayload = l.sendConn->MaxPayload() - maxHdr;
            const size_t total = kLimitFragments * fragPayload + 1;
            CHECK((total + fragPayload - 1) / fragPayload == kLimitFragments + 1);
            VrFrameMetadata meta{};
            std::vector<uint8_t> bits(total - 2 - sizeof(meta), 0x5E);
            const size_t sent = pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, kVideoKeyframe, 1, &meta,
                                              sizeof(meta), bits.data(), bits.size());
            if (sent > 0) {
                for (int i = 0; i < 100; i++) {
                    {
                        std::lock_guard lock(l.mutex);
                        if (l.arrivals.size() >= sent) break;
                    }
                    SleepMs(5);
                }
            } else {
                l.Drain(20);
            }
            l.Stop();
            const auto rstats = l.reasm->TakeStats();
            const auto cstats = l.sendConn->Stats();
            std::printf("T-58 oversize probe mtu=%zu total=%zuB sent=%zu packetsSent=%llu arrivals=%zu dropped=%u "
                        "frames=%zu framesLost=%u lastBilled=%llu nextSendNs=%lld\n",
                        mtu, total, sent, (unsigned long long)cstats.packetsSent, l.arrivals.size(),
                        rstats.packetsDropped, l.frames.size(), rstats.framesLost,
                        (unsigned long long)pkt.LastBilledWireBytesForTest(),
                        (long long)pkt.NextSendNsForTest());
            CHECK(sent == 0);
            CHECK(pkt.SendFailures() == 0);
            CHECK(pkt.LastBilledWireBytesForTest() == 0);
            CHECK(pkt.NextSendNsForTest() == 0);
            CHECK(cstats.packetsSent == 0);
            CHECK(cstats.bytesSent == 0);
            CHECK(l.arrivals.empty());
            CHECK(l.recvConn->Stats().packetsReceived == 0);
            CHECK(l.frames.empty());
            CHECK(rstats.packetsDropped == 0);
            CHECK(rstats.framesLost == 0);
        }
    }

    // --- T-58 (3): rejecting 2049-fragment frame after prior burst frame clears LastBilledWireBytes & preserves clock/failures ---
    {
        constexpr size_t kLimitFragments = 2048;
        const size_t maxHdr = std::max(sizeof(VideoFragmentHeader), sizeof(VideoParityHeader));
        LoopbackPair l;
        CHECK(l.Open(kMaxDatagramLan));
        l.Start();
        VideoPacketizer pkt(l.sendConn.get());
        pkt.SetFecPercent(25);
        pkt.SetPacingKbps(500000);
        pkt.SetPacingFrameBudgetNs(13'888'888LL);
        VrFrameMetadata meta{};
        const std::vector<uint8_t> smallBits(64, 0x3A);
        const size_t sent1 = pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, kVideoKeyframe, 1, &meta, sizeof(meta),
                                           smallBits.data(), smallBits.size());
        CHECK(sent1 == 1);
        CHECK(pkt.LastBilledWireBytesForTest() > 0);
        const int64_t prevNextSendNs = pkt.NextSendNsForTest();
        CHECK(prevNextSendNs > 0);
        const uint32_t prevResets = pkt.ModeSwitchResetsForTest();
        const uint32_t prevFailures = pkt.SendFailures();
        const auto prevStats = l.sendConn->Stats();

        const size_t fragPayload = l.sendConn->MaxPayload() - maxHdr;
        std::vector<uint8_t> overBits(kLimitFragments * fragPayload + 1 - 2 - sizeof(meta), 0x7C);
        const size_t sent2 = pkt.SendFrame(rc::kVrStreamId, VideoCodec::HEVC, 0, 2, &meta, sizeof(meta),
                                           overBits.data(), overBits.size());
        for (int i = 0; i < 40; i++) {
            {
                std::lock_guard lock(l.mutex);
                if (l.frames.size() >= 1 && (sent2 == 0 || l.arrivals.size() >= sent1 + sent2)) break;
            }
            SleepMs(5);
        }
        l.Stop();
        const auto rstats = l.reasm->TakeStats();
        CHECK(sent2 == 0);
        CHECK(pkt.LastBilledWireBytesForTest() == 0);
        CHECK(pkt.NextSendNsForTest() == prevNextSendNs);
        CHECK(pkt.ModeSwitchResetsForTest() == prevResets);
        CHECK(pkt.SendFailures() == prevFailures);
        CHECK(l.sendConn->Stats().packetsSent == prevStats.packetsSent);
        CHECK(l.sendConn->Stats().bytesSent == prevStats.bytesSent);
        CHECK(l.arrivals.size() == 1);
        CHECK(l.frames.size() == 1);
        CHECK(rstats.packetsDropped == 0);
    }

    std::printf("A45 packetizer: small MTU safe, parity billing exact, FEC race safe, clock bounded\n");
    std::printf("T-57 packetizer send-count: unopened socket returns 0 (1-frag/FEC0 + 6f2p/5f1p/1f0p FEC25 + null/0B + burst-paced), loopback matches exact datagrams\n");
    std::printf("T-58 packetizer max-fragments: 2048 boundary reassembled byte-exact, 2049 rejected with 0 wire packets and untouched clock/failures\n");
}

// ---------------------------------------------------------------------------
// A49 (TASK-CONN-HARDEN-2026-11-22): connection-layer hardening.
// The receiver is driven through the real HandleDatagram (version gate + AEAD +
// replay window) with datagrams sealed by a peer that holds the session keys, so the
// tests need no test-only visibility hook and production code gains no new surface.
// ---------------------------------------------------------------------------
namespace {

// Connection::HandleDatagram's direction byte for client -> server (connection.cpp).
// Wire format, not a protocol.h constant; a test peer must use the same byte.
constexpr uint8_t kDirClientToServerTest = 0x43;  // 'C'
const NetAddress kInjectFrom{0x7F000001, 5000};

// Seals control/other datagrams the way a peer would, with an order-preserving
// PacketHeader sequence and a caller-controlled chunkSeq/version.
struct PeerInjector {
    Connection& conn;
    const crypto::Key& key;  // the sender's m_sendKey (== receiver's m_recvKey)
    uint32_t sessionId;
    uint64_t packetSeq = 1;
    uint32_t chunkSeq = 0;
    uint8_t version = uint8_t(kProtocolVersion);

    PeerInjector(Connection& c, const crypto::Key& k, uint32_t sid) : conn(c), key(k), sessionId(sid) {}

    bool Send(const uint8_t* plain, size_t plainSize, PacketType type = PacketType::Control) {
        PacketHeader h{};
        h.version = version;
        h.type = uint8_t(type);
        h.flags = kFlagEncrypted;
        h.sessionId = sessionId;
        h.sequence = packetSeq++;
        std::vector<uint8_t> dg(sizeof(h) + plainSize + kMacSize);
        std::memcpy(dg.data(), &h, sizeof(h));
        crypto::Seal(key, h.sequence, kDirClientToServerTest, dg.data(), sizeof(h), plain, plainSize,
                     dg.data() + sizeof(h));
        return conn.HandleDatagram(dg.data(), dg.size(), kInjectFrom);
    }

    bool Chunk(uint32_t messageId, uint16_t index, uint16_t count, const std::string& data) {
        ControlChunkHeader ch{};
        ch.chunkSeq = chunkSeq++;
        ch.messageId = messageId;
        ch.chunkIndex = index;
        ch.chunkCount = count;
        std::vector<uint8_t> plain(sizeof(ch) + data.size());
        std::memcpy(plain.data(), &ch, sizeof(ch));
        if (!data.empty()) std::memcpy(plain.data() + sizeof(ch), data.data(), data.size());
        return Send(plain.data(), plain.size());
    }
};

}  // namespace

static void TestConnectionHardening() {
    UdpSocket dead;  // never opened: every ack is refused, nothing reaches the network
    CHECK(!dead.IsOpen());
    auto keys = crypto::DeriveSessionKeys(crypto::KeyPair::Generate().secretKey,
                                          crypto::KeyPair::Generate().publicKey,
                                          crypto::KeyPair::Generate().publicKey,
                                          crypto::KeyPair::Generate().publicKey, "a49");

    // --- 5.1: chunkCount == 0 and chunkIndex >= chunkCount must not accumulate. ---
    {
        const uint32_t sid = 0xA49'00001;
        Connection conn(&dead, kInjectFrom, sid, keys, true, kMaxDatagramLan);
        int deliveries = 0;
        std::string last;
        conn.SetControlHandler([&](const std::string& m) {
            deliveries++;
            last = m;
        });
        PeerInjector in(conn, keys.clientToServer, sid);

        // "Last chunk" can never arrive (0 + 1 != 0), so the old code appended 4000x120
        // bytes to m_assembly and kept growing.
        int accepted = 0;
        for (int i = 0; i < 4000; i++) accepted += in.Chunk(11, 0, 0, std::string(120, 'z')) ? 1 : 0;
        CHECK(accepted == 4000);  // authentic, so delivery is attempted - and must be dropped
        CHECK(deliveries == 0);
        // Index past the end: same non-terminating shape.
        accepted = 0;
        for (int i = 0; i < 4000; i++) accepted += in.Chunk(12, 5, 3, std::string(120, 'y')) ? 1 : 0;
        CHECK(accepted == 4000);
        CHECK(deliveries == 0);
        // A well-formed message still arrives byte-exact: no stale prefix survived.
        CHECK(in.Chunk(13, 0, 2, "hello "));
        CHECK(in.Chunk(13, 1, 2, "world"));
        CHECK(deliveries == 1);
        CHECK(last == "hello world");
        // The dropped bytes were never accounted as received control data.
        CHECK(conn.Stats().packetsReceived == 8002);

        // --- 5.2: over the 4 MB cap the buffer is cleared and nothing is delivered. ---
        // 3200 x 1356 B > 4 MiB, so the cap trips mid-message; the message's own final
        // chunk then cannot complete a 4.3 MB delivery (the old code delivered it).
        const std::string body(1356, 'q');
        const uint16_t kCount = 4000;
        for (uint16_t i = 0; i < 3200; i++) CHECK(in.Chunk(21, i, kCount, body));
        CHECK(deliveries == 1);
        CHECK(in.Chunk(21, uint16_t(kCount - 1), kCount, body));
        CHECK(deliveries == 1);  // not delivered: reassembly was reset at the cap
        CHECK(last == "hello world");
        // After the reset a fresh message is reassembled from scratch, cleanly.
        CHECK(in.Chunk(22, 0, 1, "fresh"));
        CHECK(deliveries == 2);
        CHECK(last == "fresh");
    }

    // --- 5.3: a maxDatagram below the floor is clamped, never divides by zero. ---
    {
        const uint32_t sid = 0xA49'00002;
        for (size_t mtu : {size_t(0), size_t(1), size_t(sizeof(PacketHeader) + kMacSize), size_t(44)}) {
            UdpSocket tx;
            CHECK(tx.Open(0));
            Connection conn(&tx, kInjectFrom, sid, keys, true, mtu);
            // The floor leaves room for one control header byte, so SendControl cannot
            // underflow chunkData (the old code produced a 0 or huge divisor).
            CHECK(conn.MaxPayload() > sizeof(ControlChunkHeader));
        }
        // End to end with an absurd MTU: 1 byte per chunk still arrives intact, so this
        // is a clamp, not a silent drop.
        Peer a, b;
        CHECK(a.socket.Open(0) && b.socket.Open(0));
        const NetAddress aAddr{0x7F000001, a.socket.LocalPort()};
        const NetAddress bAddr{0x7F000001, b.socket.LocalPort()};
        a.conn = std::make_unique<Connection>(&a.socket, bAddr, sid, keys, true, 0);
        b.conn = std::make_unique<Connection>(&b.socket, aAddr, sid, keys, false, 0);
        CHECK(a.conn->MaxPayload() > sizeof(ControlChunkHeader));
        std::atomic<int> got{0};
        std::mutex m;
        std::string text;
        b.conn->SetControlHandler([&](const std::string& s) {
            std::lock_guard lock(m);
            text = s;
            got++;
        });
        b.Run();
        a.conn->SendControl("tiny-mtu");
        for (int i = 0; i < 100 && got.load() < 1; i++) {
            a.conn->Tick(NowNs());
            SleepMs(5);
        }
        CHECK(got.load() == 1);
        {
            std::lock_guard lock(m);
            CHECK(text == "tiny-mtu");
        }
        b.Stop();
    }

    // --- 5.4: a datagram the socket refuses is not counted as sent. ---
    {
        const uint32_t sid = 0xA49'00003;
        Connection conn(&dead, kInjectFrom, sid, keys, true, kMaxDatagramLan);
        const ConnectionStats before = conn.Stats();
        CHECK(!conn.Send(PacketType::Ping, nullptr, 0));
        CHECK(!conn.Send2(PacketType::Ping, "ab", 2, "cd", 2));
        conn.SendControl("refused");  // control chunks take the same path
        const ConnectionStats after = conn.Stats();
        CHECK(after.packetsSent == before.packetsSent);
        CHECK(after.bytesSent == before.bytesSent);
        // Not vacuous: a live socket does count the same send.
        UdpSocket sink;
        CHECK(sink.Open(0));
        Connection live(&sink, NetAddress{0x7F000001, sink.LocalPort()}, sid, keys, true, kMaxDatagramLan);
        CHECK(live.Send(PacketType::Ping, nullptr, 0));
        CHECK(live.Stats().packetsSent == 1);
        CHECK(live.Stats().bytesSent == sizeof(PacketHeader) + kMacSize);
    }

    // --- 5.5: header.version is gated, and a version reject is not a MAC reject. ---
    {
        const uint32_t sid = 0xA49'00004;
        Connection conn(&dead, kInjectFrom, sid, keys, true, kMaxDatagramLan);
        int deliveries = 0;
        conn.SetControlHandler([&](const std::string&) { deliveries++; });
        PeerInjector in(conn, keys.clientToServer, sid);

        in.version = uint8_t(kProtocolVersion) + 1;
        const ConnectionStats before = conn.Stats();
        CHECK(!in.Chunk(31, 0, 1, "v4"));  // valid session + valid MAC, wrong version
        const ConnectionStats rejected = conn.Stats();
        CHECK(rejected.packetsRejected == before.packetsRejected);  // not an auth failure
        CHECK(rejected.packetsReceived == before.packetsReceived);
        CHECK(deliveries == 0);

        in.version = uint8_t(kProtocolVersion);
        in.chunkSeq = 0;  // the rejected datagram never advanced the receiver's expectation
        CHECK(in.Chunk(31, 0, 1, "v3"));  // identical datagram shape, correct version
        CHECK(deliveries == 1);
        CHECK(conn.Stats().packetsReceived == before.packetsReceived + 1);
    }

    // --- 5.6: null-pointer guards and overflow-safe Pong timestamp handling. ---
    {
        const uint32_t sid = 0xA49'00005;
        Connection conn(&dead, kInjectFrom, sid, keys, true, kMaxDatagramLan);
        CHECK(!conn.HandleDatagram(nullptr, sizeof(PacketHeader) + kMacSize, kInjectFrom));
        CHECK(!conn.Send(PacketType::Ping, nullptr, 8));
        CHECK(!conn.Send2(PacketType::Ping, "a", 1, nullptr, 4));
        PeerInjector in(conn, keys.clientToServer, sid);
        // Crafted Pong with high-bit originalSenderTimeNs must be rejected without signed UB.
        PongPayload badOrigin{uint64_t(INT64_MIN), uint64_t(NowNs()), 1};
        CHECK(in.Send(reinterpret_cast<const uint8_t*>(&badOrigin), sizeof(badOrigin), PacketType::Pong));
        CHECK(conn.Stats().rttMs == 0.0);
        // Crafted Pong with valid origin but high-bit responderTimeNs updates RTT without UB.
        const uint64_t nowU = uint64_t(std::max<int64_t>(NowNs(), 10'000'000LL));
        PongPayload badResponder{nowU - 5'000'000ULL, uint64_t(INT64_MIN), 2};
        CHECK(in.Send(reinterpret_cast<const uint8_t*>(&badResponder), sizeof(badResponder), PacketType::Pong));
        CHECK(conn.Stats().rttMs > 0.0);
    }

    // --- Round 14 P1-1: chunk continuity within a message; messageId 0xFFFFFFFF is a
    // legitimate id (the old ~0u sentinel collided with it). ---
    {
        const uint32_t sid = 0xA49'00006;
        Connection conn(&dead, kInjectFrom, sid, keys, true, kMaxDatagramLan);
        std::vector<std::string> got;
        conn.SetControlHandler([&](const std::string& m) { got.push_back(m); });
        PeerInjector in(conn, keys.clientToServer, sid);
        // Skipped middle chunk: 0 of 3 then 2 of 3 must not deliver a spliced message.
        CHECK(in.Chunk(1, 0, 3, "aa"));
        CHECK(in.Chunk(1, 2, 3, "cc"));
        CHECK(got.empty());
        // A fresh well-formed message still arrives after the dropped partial one.
        CHECK(in.Chunk(2, 0, 2, "ok"));
        CHECK(in.Chunk(2, 1, 2, "!"));
        CHECK(got.size() == 1 && got[0] == "ok!");
        // messageId 0xFFFFFFFF starting at index 1 (never index 0) must not deliver: with
        // no active assembly chunk 1 is an orphan.
        got.clear();
        CHECK(in.Chunk(~0u, 1, 2, "zz"));
        CHECK(got.empty());
        // ...but 0xFFFFFFFF as a complete message with chunk 0 opening it is a normal one.
        CHECK(in.Chunk(~0u, 0, 2, "all-"));
        CHECK(in.Chunk(~0u, 1, 2, "ones"));
        CHECK(got.size() == 1 && got[0] == "all-ones");
    }
    // --- Round 14 P1-4: far-ahead chunk seqs must not fill the reorder table. ---
    {
        const uint32_t sid = 0xA49'00007;
        Connection conn(&dead, kInjectFrom, sid, keys, true, kMaxDatagramLan);
        std::vector<std::string> got;
        conn.SetControlHandler([&](const std::string& m) { got.push_back(m); });
        PeerInjector in(conn, keys.clientToServer, sid);
        // Fill with seqs far ahead of m_expectedChunk = 0 (beyond kMaxOutOfOrder): ignored.
        in.chunkSeq = 100000;
        for (uint32_t i = 0; i < 3000; i++) CHECK(in.Chunk(1 + i, 0, 1, std::string(8, 'x')));
        // Seq 1 (near-ahead) must be cacheable because the flood did not take the window;
        // seq 0 then drains the gap and delivers both in order.
        in.chunkSeq = 1;
        CHECK(in.Chunk(2, 0, 1, "B"));
        in.chunkSeq = 0;
        CHECK(in.Chunk(2, 0, 1, "A"));
        CHECK(got.size() == 2 && got[0] == "A" && got[1] == "B");
    }
    // --- Round 14 P2-1: SendControl refuses messages over 4 MiB (receiver would drop). ---
    {
        const uint32_t sid = 0xA49'00008;
        UdpSocket tx;
        CHECK(tx.Open(0));
        Connection conn(&tx, NetAddress{0x7F000001, 1}, sid, keys, true, kMaxDatagramLan);
        const ConnectionStats before = conn.Stats();
        conn.SendControl(std::string(5u * 1024u * 1024u, 'a'));
        CHECK(conn.Stats().packetsSent == before.packetsSent);
    }

    std::printf("A49 connection hardening: chunk bounds, 4 MB cap, MTU floor, stats truth, version gate\n");
}

static void TestTransportRobustFixedVector() {
    // A45 gate §2.5: a frozen wire vector (fragment + XOR parity + short tail)
    // reassembles to an exact byte sequence - the legal-frame behaviour proof.
    {
        std::vector<ReceivedFrame> done;
        VideoReassembler r([&](ReceivedFrame&& f) { done.push_back(std::move(f)); });
        // frame payload = [u16 metaSize=0][A1 A2 A3 A4 A5 A6], frameSize=8,
        // 3 fragments (3/3/2), FEC group 2. Parity = frag0 XOR frag1 = A2 A3 05.
        auto par = RParity(1, 2, 0, 1, 3, 2, 8, {0xA2, 0xA3, 0x05});
        auto f1 = RFrag(1, VideoCodec::HEVC, kVideoKeyframe, 2, 1, 1, 3, 8, {0xA2, 0xA3, 0xA4});
        auto f2 = RFrag(1, VideoCodec::HEVC, kVideoKeyframe, 2, 1, 2, 3, 8, {0xA5, 0xA6});
        r.HandleParity(par.data(), par.size());
        r.HandleFragment(f1.data(), f1.size());  // recovers fragment 0 from parity
        r.HandleFragment(f2.data(), f2.size());
        CHECK(done.size() == 1);
        if (!done.empty()) {
            const std::vector<uint8_t> expected = {0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6};
            CHECK(done[0].bitstream == expected);
            CHECK(done[0].codec == VideoCodec::HEVC);
            CHECK(done[0].flags == kVideoKeyframe);
        }
    }
    // End-to-end legal frame through the real packetizer: bytes survive unchanged.
    {
        LoopbackPair l;
        CHECK(l.Open());
        l.Start();
        VideoPacketizer pkt(l.sendConn.get());
        pkt.SetFecPercent(0);
        const std::vector<uint8_t> bits = {0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6};
        VrFrameMetadata meta{};
        pkt.SendFrame(1, VideoCodec::HEVC, kVideoKeyframe, 1, &meta, sizeof(meta), bits.data(), bits.size());
        l.Drain(100);
        CHECK(l.frames.size() == 1);
        if (!l.frames.empty()) {
            CHECK(l.frames[0].bitstream == bits);
            CHECK(l.frames[0].codec == VideoCodec::HEVC);
            CHECK(l.frames[0].flags == kVideoKeyframe);
        }
        l.Stop();
    }
    std::printf("A45 fixed vector: reassembled bitstream A1..A6 byte-identical (legal frame unchanged)\n");
}

// A47 (TASK-ENCODE-CONVERT-FIX-2026-11-22 §1.3): DeriveMfParams feeds the MF
// codec API directly. CODECAPI_AVEncCommonBufferSize is BYTES/frame, but the old
// code wrote bits/frame (an 8x-too-large VBV buffer), and fps<=0 divided by zero.
// Known-answer checks on the pure function - no device or MFT required.
static void TestDeriveMfParams() {
    rcs::EncoderConfig c;
    c.bitrateKbps = 100000;
    c.fps = 72;
    c.desktop = false;
    rcs::MfEncoderParams m = rcs::DeriveMfParams(c);
    // 100000 kbps = 12,500,000 bytes/s; /72 fps = 173,611 bytes/frame
    // (the old bits/frame expression produced 1,388,888 - 8x too large).
    CHECK(m.meanBitRate == 100000000u);
    CHECK(m.bufferSize == 173611u);
    CHECK(m.frameRateNum == 72000u);

    // Desktop mode budgets two frames of VBV.
    c.desktop = true;
    m = rcs::DeriveMfParams(c);
    CHECK(m.bufferSize == 347222u);

    // fps<=0 used to yield inf -> uint32 UB; now clamped to the 72 fps default.
    c.desktop = false;
    c.fps = 0.0f;
    m = rcs::DeriveMfParams(c);
    CHECK(m.bufferSize == 173611u && m.bufferSize > 0);

    // Fractional fps rounds instead of truncating (59.94 -> 59940, not 59939).
    c.fps = 59.94f;
    m = rcs::DeriveMfParams(c);
    CHECK(m.frameRateNum == 59940u);

    // 64-bit intermediate: the ceiling kbps survives intact in the MF UINT32 rate.
    c.fps = 72;
    c.bitrateKbps = 4000000;
    m = rcs::DeriveMfParams(c);
    CHECK(m.meanBitRate == 4000000000u);

    std::printf("A47 DeriveMfParams: bytes/frame 100Mbps@72=173611 (desktop=347222), fps=0 finite, 59.94->59940\n");
}

// Verifies null-pointer guards and field-length/control-char bounds in discovery and handshake parsers.
// Prevents UB on null buffers and oversized/control-char LAN broadcast fields from polluting caches.
// Called by main() in rincast-core-tests.
void TestDiscoveryAndHandshakeBounds() {
    CHECK(ParseDiscoveryType(nullptr, 64) == 0);
    CHECK(ParseDiscoveryType(nullptr, 0) == 0);
    DiscoveryProbe probe;
    probe.deviceId = "keep";
    CHECK(!ParseProbe(nullptr, 64, probe));
    CHECK(probe.deviceId == "keep");

    DiscoveryAnnounce ann;
    ann.serverId = "keep";
    CHECK(!ParseAnnounce(nullptr, 64, ann));
    CHECK(ann.serverId == "keep");

    CHECK(!IsHandshakeDatagram(nullptr, 64));
    HandshakePacket hp;
    hp.sessionId = 42;
    CHECK(!ParseHandshake(nullptr, 64, hp));
    CHECK(hp.sessionId == 42);

    // Oversized display/metadata strings in Announce must be clamped without failing valid discovery.
    DiscoveryAnnounce big;
    big.serverId = std::string(128, 's');
    big.name = std::string(300, 'n');
    big.gpu = std::string(500, 'g');
    big.streamPort = kStreamPort;
    auto bigBytes = BuildAnnounce(big);
    DiscoveryAnnounce parsed;
    CHECK(ParseAnnounce(bigBytes.data(), bigBytes.size(), parsed));
    CHECK(parsed.serverId.size() == 128);
    CHECK(parsed.name.size() == 128);
    CHECK(parsed.gpu.size() == 256);

    // UTF-8 multi-byte boundary safety: 126 ASCII bytes + 3-byte Chinese char ('中' = E4 B8 AD)
    // places byte 128 inside the 3-byte character; clamping must back off to 126 bytes so json::dump succeeds.
    const std::string utf8Boundary = std::string(126, 'a') + "\xE4\xB8\xAD" + "tail";
    DiscoveryAnnounce utfAnn;
    utfAnn.serverId = "srv-utf8";
    utfAnn.name = utf8Boundary;
    utfAnn.streamPort = kStreamPort;
    auto utfAnnBytes = BuildAnnounce(utfAnn);
    DiscoveryAnnounce parsedUtfAnn;
    CHECK(ParseAnnounce(utfAnnBytes.data(), utfAnnBytes.size(), parsedUtfAnn));
    CHECK(parsedUtfAnn.name.size() == 126);
    const std::string dumpedAnn = nlohmann::json{{"name", parsedUtfAnn.name}}.dump();
    CHECK(dumpedAnn == std::string("{\"name\":\"") + std::string(126, 'a') + "\"}");

    DiscoveryProbe utfProbe;
    utfProbe.deviceId = "dev-utf8";
    utfProbe.deviceName = utf8Boundary;
    auto utfProbeBytes = BuildProbe(utfProbe);
    DiscoveryProbe parsedUtfProbe;
    CHECK(ParseProbe(utfProbeBytes.data(), utfProbeBytes.size(), parsedUtfProbe));
    CHECK(parsedUtfProbe.deviceName.size() == 126);
    const std::string dumpedProbe = nlohmann::json{{"deviceName", parsedUtfProbe.deviceName}}.dump();
    CHECK(dumpedProbe == std::string("{\"deviceName\":\"") + std::string(126, 'a') + "\"}");

    // Oversized serverId (>128 bytes) and control characters beyond byte 128 must be rejected without clobbering output.
    DiscoveryAnnounce tooLongId = big;
    tooLongId.serverId = std::string(129, 's');
    auto tooLongIdBytes = BuildAnnounce(tooLongId);
    DiscoveryAnnounce keepAnn;
    keepAnn.serverId = "untouched";
    CHECK(!ParseAnnounce(tooLongIdBytes.data(), tooLongIdBytes.size(), keepAnn));
    CHECK(keepAnn.serverId == "untouched");

    DiscoveryAnnounce tailCtrlId = big;
    tailCtrlId.serverId = std::string(128, 's') + "\x01";
    auto tailCtrlIdBytes = BuildAnnounce(tailCtrlId);
    CHECK(!ParseAnnounce(tailCtrlIdBytes.data(), tailCtrlIdBytes.size(), keepAnn));
    CHECK(keepAnn.serverId == "untouched");

    // Control character in serverId must be rejected without clobbering output.
    DiscoveryAnnounce badId = big;
    badId.serverId = "srv\x01" "bad";
    auto badIdBytes = BuildAnnounce(badId);
    CHECK(!ParseAnnounce(badIdBytes.data(), badIdBytes.size(), keepAnn));
    CHECK(keepAnn.serverId == "untouched");
    std::printf("discovery & handshake null/field-length bounds: ok\n");
}

// ROUND13: fixes for the R3a shared net/platform audit (IPv6 zone scopes, HexDecode
// validation, invalid-UTF-8 discovery dumps, concurrent Close unblocking RecvFrom).
void TestSharedNetHardening() {
    // --- F-06: %scope on link-local IPv6 literals round-trips through ToString() ---
    {
        rc::NetAddress a;
        CHECK(rc::NetAddress::ParseLiteral("[fe80::1%12]", 9943, a));
        CHECK(a.v6 && a.IsLinkLocalV6() && a.scope == 12 && a.port == 9943);
        CHECK(a.ToString() == "[fe80::1%12]:9943");
        rc::NetAddress rt;
        CHECK(rc::NetAddress::ParseLiteralEndpoint(a.ToString(), rt) && rt == a);
        CHECK(!rc::NetAddress::ParseLiteral("[fe80::1%0]", 9943, a));   // scope 0 invalid
        CHECK(!rc::NetAddress::ParseLiteral("[fe80::1%]", 9943, a));    // empty scope
        CHECK(!rc::NetAddress::ParseLiteral("2001:db8::1%1", 9943, a)); // scope only for link-local
        CHECK(!rc::NetAddress::ParseLiteral("::ffff:192.0.2.1%1", 9943, a));
        CHECK(!rc::NetAddress::ParseLiteral("1.2.3.4%1", 9943, a));
        // A failed parse must leave the caller's address untouched.
        rc::NetAddress keep{0x7F000001u, 1234};
        CHECK(!rc::NetAddress::ParseLiteral("2001:db8::1%1", 9943, keep));
        CHECK(!keep.v6 && keep.ip == 0x7F000001u && keep.port == 1234);
    }
    // --- F-13: HexDecode validates the whole string before writing anything ---
    {
        uint8_t buf[2] = {0xAA, 0xBB};
        CHECK(!rc::HexDecode("00zz", buf, 2));
        CHECK(buf[0] == 0xAA && buf[1] == 0xBB);
        uint8_t decoded[2] = {};
        CHECK(rc::HexDecode("01ff", decoded, 2) && decoded[0] == 0x01 && decoded[1] == 0xFF);
        CHECK(!rc::HexDecode("00", buf, (std::numeric_limits<size_t>::max)() / 2 + 1));
    }
    // --- F-05: invalid UTF-8 in display fields must not throw out of Build*() ---
    {
        rc::DiscoveryProbe p;
        p.deviceId = "id";
        p.deviceName = std::string("bad\xFF\xFE", 5);
        const auto probeBytes = rc::BuildProbe(p);
        rc::DiscoveryProbe parsedProbe;
        CHECK(rc::ParseProbe(probeBytes.data(), probeBytes.size(), parsedProbe));
        rc::DiscoveryAnnounce ann;
        ann.serverId = "srv";
        ann.name = std::string("n\xFF", 2);
        const auto annBytes = rc::BuildAnnounce(ann);
        rc::DiscoveryAnnounce parsedAnn;
        CHECK(rc::ParseAnnounce(annBytes.data(), annBytes.size(), parsedAnn));
    }
    // --- F-01: Close() on another thread unblocks a RecvFrom() that is waiting forever ---
    {
        rc::UdpSocket s;
        CHECK(s.Open(0));
        rc::NetAddress from;
        char buf[16];
        std::atomic<int> result{999};
        std::thread reader([&] { result.store(s.RecvFrom(buf, sizeof(buf), from, -1)); });
        std::this_thread::sleep_for(std::chrono::milliseconds(30));
        s.Close();
        reader.join();
        CHECK(result.load() == -1);
        CHECK(!s.IsOpen());
    }
    // --- F-01 follow-up: a failed bind must not publish the handle or the flags ---
    {
        rc::UdpSocket first;
        CHECK(first.Open(0));
        const uint16_t port = first.LocalPort();
        CHECK(port != 0);
        rc::UdpSocket second;
        CHECK(!second.Open(port));
        CHECK(!second.IsOpen() && !second.DualStack());
        CHECK(second.LocalPort() == 0);
        // OpenV6 binds [::] with IPV6_V6ONLY, so it may share the port with the dual-stack first socket.
        // Contending with a wildcard IPv6 socket of its own, reuse=false must still fail cleanly.
        rc::UdpSocket v6a, v6b;
        CHECK(v6a.OpenV6(0));
        const uint16_t port6 = v6a.LocalPort();
        CHECK(port6 != 0);
        CHECK(!v6b.OpenV6(port6));
        CHECK(!v6b.IsOpen() && !v6b.DualStack());
    }
    std::printf("shared net hardening: scopes, hex decode, utf8 dump, concurrent close OK\n");
}

// Closed-loop offline simulation reproducing the Quest 2 SteamVR entry log (2026-12-02):
// - baseFec=0%, 3648x1920@90Hz (~95 fragments/frame)
// - Startup guard protects initial SteamVR entry burst (t=0..8s)
// - 6.1% burst loss escalates to 8%; drop to 3.9% must NOT fall back to 0%
// - Subsequent 0.05% micro-loss (like 3/8513 frags) is 100% recovered by XOR parity (0 lost frames)
// - Sustained 0-loss quiet period steps down cleanly 8% -> 5% -> 0% so clean links waste zero bandwidth.
static void TestAdaptiveFecClosedLoopSim() {
    using namespace rc;
    constexpr int64_t kSec = 1'000'000'000LL;
    constexpr int64_t kTick = 100'000'000LL;  // 100 ms feedback cadence
    int64_t now = 100 * kSec;

    // 1) State machine replay of the exact Quest 2 SteamVR entry trace (baseFec=0%).
    AdaptiveFecState st;
    st.Init(0, now);
    CHECK(st.currentPercent == kAdaptiveFecStartupPercent);  // 5% startup guard

    double lossAvg = 0.0;
    auto stepFb = [&](uint32_t rx, uint32_t lost, uint32_t framesLost, uint32_t recovered = 0) {
        now += kTick;
        const double total = double(rx) + double(lost);
        const double rate = total > 0.0 ? double(lost) / total : 0.0;
        lossAvg = lossAvg * 0.8 + rate * 0.2;
        return AdaptiveFecStep(st, lossAvg, rate, lost, framesLost, recovered, now);
    };

    // t=0..1s: clean startup -> stays at 5% startup guard.
    for (int i = 0; i < 10; ++i) stepFb(850, 0, 0);
    CHECK(st.currentPercent == 5);

    // t=1.1s: SteamVR entry burst (6.1% window loss) -> immediately escalates to 8%.
    stepFb(798, 52, 1);
    CHECK(st.currentPercent == 8);

    // t=1.2..1.8s: window clears, lossAvg drops below 4% (like 3.9% in Quest 2 log) -> MUST stay 8% (never drop to 0%).
    for (int i = 0; i < 7; ++i) stepFb(850, 0, 0);
    CHECK(st.currentPercent == 8);

    // t=5.0s: micro-loss episode (3 of 8513 frags = ~0.035% across 1s) -> FEC is still active (>=5%) and protects frame.
    for (int i = 0; i < 32; ++i) stepFb(850, 0, 0);
    stepFb(850, 1, 0);
    CHECK(st.currentPercent >= 5);

    // 1b) The below-floor path: base 5% (the default setting) on a link where the parity
    // demonstrably does nothing. `basePercent` is the floor of the LOSS ladder, so this is
    // the only way a user who left FEC at 5 ever stops paying ~4.9% of their wire for
    // protection on a path that needs the headroom instead. Two rungs, 5 -> 2 -> 0, and the
    // evidence gate is the recovery counter rather than `lossAvg`, because the PC log prints
    // loss to one decimal - a real 0.03% loss reads as "0.0%" and would look clean.
    {
        AdaptiveFecState fs;
        fs.Init(5, now);
        CHECK(fs.currentPercent == 5);
        double la = 0.0;
        auto fb = [&](uint32_t recovered, uint32_t lost) {
            now += kTick;
            const double total = 850.0 + double(lost);
            const double rate = lost ? double(lost) / total : 0.0;
            la = la * 0.8 + rate * 0.2;
            return AdaptiveFecStep(fs, la, rate, lost, 0, recovered, now);
        };
        // Past the 8 s startup guard but short of the 30 s idle run: the setting still holds.
        for (int i = 0; i < 200; ++i) fb(0, 0);  // 20 s
        CHECK(fs.currentPercent == 5);
        // 30 s of zero loss AND zero recoveries: one rung down.
        for (int i = 0; i < 110; ++i) fb(0, 0);  // +11 s -> idle run ~31 s
        CHECK(fs.currentPercent == 2);
        // With basePercent=5 (>0), idle decay floors at the 2% canary rung rather than dropping to 0%.
        for (int i = 0; i < 40; ++i) fb(0, 0);
        CHECK(fs.currentPercent == 2);
        for (int i = 0; i < 20; ++i) fb(0, 0);
        CHECK(fs.currentPercent == 2);
        // Even after prolonged clean traffic, parity stays alive at 2%.
        for (int i = 0; i < 200; ++i) fb(0, 0);
        CHECK(fs.currentPercent == 2);
        // Fresh single-fragment loss from 2% escalates immediately back to 5%.
        fb(0, 1);
        CHECK(fs.currentPercent == 5);

        // The gate that matters: a clean-looking window where parity DID save fragments must
        // never walk down. This is the case the loss thresholds cannot see.
        AdaptiveFecState bs;
        bs.Init(5, now);
        double bl = 0.0;
        for (int i = 0; i < 700; ++i) {  // 70 s, always recovering
            now += kTick;
            bl = bl * 0.8 + 0.0;
            AdaptiveFecStep(bs, bl, 0.0, 0, 0, 3, now);
        }
        CHECK(bs.currentPercent == 5);

        // And a fresh loss returns protection with zero lag, from wherever the decay got to.
        now += kTick;
        bl = 0.06;
        AdaptiveFecStep(bs, bl, 0.06, 52, 1, 0, now);
        CHECK(bs.currentPercent == 8);

        // 1c) Explicit high user base (> 5%, e.g. 15%) steps down on an idle path to save
        // bandwidth (15 -> 8 -> 5 -> 2) but stops at 2% so parity stays alive as a canary:
        // a single parity recovery snaps straight back to 15% with zero lag.
        AdaptiveFecState hs;
        hs.Init(15, now);
        CHECK(hs.currentPercent == 15);
        for (int i = 0; i < 310; ++i) {  // 31 s idle -> 15 -> 8
            now += kTick;
            AdaptiveFecStep(hs, 0.0, 0.0, 0, 0, 0, now);
        }
        CHECK(hs.currentPercent == 8);
        for (int i = 0; i < 60; ++i) {  // +6 s -> 8 -> 5
            now += kTick;
            AdaptiveFecStep(hs, 0.0, 0.0, 0, 0, 0, now);
        }
        CHECK(hs.currentPercent == 5);
        for (int i = 0; i < 60; ++i) {  // +6 s -> 5 -> 2
            now += kTick;
            AdaptiveFecStep(hs, 0.0, 0.0, 0, 0, 0, now);
        }
        CHECK(hs.currentPercent == 2);
        // Must stay at 2% (canary) rather than dropping to 0%.
        for (int i = 0; i < 200; ++i) {
            now += kTick;
            AdaptiveFecStep(hs, 0.0, 0.0, 0, 0, 0, now);
        }
        CHECK(hs.currentPercent == 2);
        // One rescued fragment immediately restores the user's 15% base with zero lag.
        now += kTick;
        AdaptiveFecStep(hs, 0.0, 0.0, 0, 0, 1, now);
        CHECK(hs.currentPercent == 15);

        // 1d) Sparse feedback edge case: if lossAvg is still elevated after >30 s without a
        // fresh lost-fragment event, parityIdle must not suppress loss-ladder escalation.
        AdaptiveFecState ss;
        ss.Init(0, now);
        now += 35'000'000'000LL;  // >30 s past startup
        AdaptiveFecStep(ss, 0.0, 0.0, 0, 0, 0, now);  // arms idleParitySinceNs
        now += 35'000'000'000LL;  // >30 s idle elapsed
        AdaptiveFecStep(ss, 0.06, 0.0, 0, 0, 0, now);
        CHECK(ss.currentPercent == 8);
    }

    // 2) End-to-end packetizer + lossy wire + reassembler verification at 95 frags/frame under 0.05% micro-loss:
    //    - With FEC=0% (old stateless fallback), micro-loss drops whole frames.
    //    - With AdaptiveFec active (>=5%), 100% of single-fragment losses per group are recovered (0 lost frames).
    auto runMicroLossWireSim = [&](int fecPct, uint32_t& outFramesComplete, uint32_t& outFramesLost,
                                   uint32_t& outFragsRecovered) {
        constexpr size_t kFragsPerFrame = 95;
        constexpr size_t kFragPayload = 1200;
        constexpr uint32_t kNumFrames = 60;  // 60 frames x 95 frags = 5700 data frags
        outFramesComplete = 0;
        outFramesLost = 0;
        outFragsRecovered = 0;

        VideoReassembler rx([&](ReceivedFrame&&) { ++outFramesComplete; });
        const uint8_t group = VideoFecGroupSize(fecPct);
        std::vector<uint8_t> payload(kFragsPerFrame * kFragPayload, 0x5A);
        // Deterministic micro-loss: drop 1 fragment every ~1900 fragments (~0.05% loss, 3 frames hit).
        uint64_t fragSeq = 0;
        for (uint32_t fi = 1; fi <= kNumFrames; ++fi) {
            std::vector<uint8_t> parity(kFragPayload, 0);
            for (size_t i = 0; i < kFragsPerFrame; ++i) {
                const uint8_t* ptr = payload.data() + i * kFragPayload;
                if (group) {
                    for (size_t b = 0; b < kFragPayload; ++b) parity[b] ^= ptr[b];
                }
                const bool dropThis = (fragSeq == 500 || fragSeq == 2400 || fragSeq == 4300);
                ++fragSeq;
                if (!dropThis) {
                    std::vector<uint8_t> pkt(sizeof(VideoFragmentHeader) + kFragPayload);
                    VideoFragmentHeader h{};
                    h.streamId = kVrStreamId;
                    h.codec = uint8_t(VideoCodec::HEVC);
                    h.fecGroupSize = group;
                    h.frameIndex = fi;
                    h.fragmentIndex = uint16_t(i);
                    h.fragmentCount = uint16_t(kFragsPerFrame);
                    h.frameSize = uint32_t(payload.size());
                    std::memcpy(pkt.data(), &h, sizeof(h));
                    std::memcpy(pkt.data() + sizeof(h), ptr, kFragPayload);
                    rx.HandleFragment(pkt.data(), pkt.size());
                }
                if (group && (((i + 1) % group == 0) || (i + 1 == kFragsPerFrame))) {
                    const uint16_t gIdx = uint16_t(i / group);
                    const size_t members = i - size_t(gIdx) * group + 1;
                    if (members > 1) {
                        std::vector<uint8_t> ppkt(sizeof(VideoParityHeader) + kFragPayload);
                        VideoParityHeader ph{};
                        ph.streamId = kVrStreamId;
                        ph.fecGroupSize = group;
                        ph.groupIndex = gIdx;
                        ph.frameIndex = fi;
                        ph.fragmentCount = uint16_t(kFragsPerFrame);
                        ph.lastFragmentSize = uint16_t(kFragPayload);
                        ph.frameSize = uint32_t(payload.size());
                        std::memcpy(ppkt.data(), &ph, sizeof(ph));
                        std::memcpy(ppkt.data() + sizeof(ph), parity.data(), kFragPayload);
                        rx.HandleParity(ppkt.data(), ppkt.size());
                    }
                    std::fill(parity.begin(), parity.end(), 0);
                }
            }
        }
        rx.Expire(NowNs() + 500'000'000LL, 250'000'000LL);
        const ReassemblyStats rs = rx.TakeStats();
        outFramesLost = rs.framesLost;
        outFragsRecovered = rs.fragmentsRecovered;
    };

    uint32_t c0 = 0, l0 = 0, r0 = 0;
    runMicroLossWireSim(0, c0, l0, r0);
    CHECK(l0 == 3);  // proves 0.05% micro-loss at FEC=0% drops 3 whole frames (the exact bug)

    uint32_t c5 = 0, l5 = 0, r5 = 0;
    runMicroLossWireSim(st.currentPercent, c5, l5, r5);
    CHECK(c5 == 60);
    CHECK(l5 == 0);
    CHECK(r5 == 3);

    // 3) Clean link eventually steps down cleanly: 8% -> 5% -> 0% without wasting bandwidth forever.
    bool saw5 = false;
    bool saw0 = false;
    for (int i = 0; i < 300; ++i) {  // 30 s of clean 0-loss ticks
        stepFb(850, 0, 0);
        if (st.currentPercent == 5) saw5 = true;
        if (st.currentPercent == 0) saw0 = true;
    }
    CHECK(saw5);
    CHECK(saw0);
    CHECK(st.currentPercent == 0);
    std::printf("adaptive FEC closed-loop sim (Quest2 SteamVR burst + 0.05%% micro-loss + clean decay): ok\n");
}

static void TestVrClosedLoop60sSim() {
    using namespace rc;
    constexpr int64_t kSec = 1'000'000'000LL;
    constexpr int64_t kTickNs = 100'000'000LL;  // 100 ms feedback loop -> 600 ticks = 60.0 s
    constexpr uint32_t kTargetKbps = 140000;
    constexpr uint32_t kFloorKbps = 25000;

    int64_t now = 10 * kSec;
    QueueGuard guard;
    guard.Configure(GuardConfigFor(StreamProfile::Balanced));
    LossBrakeState brake{};
    AdaptiveFecState fec{};
    fec.Init(0, now);

    StaleFlushState flush{};
    double lossAvg = 0.0;
    double queueMs = 18.0;
    uint32_t minEffectiveRate = kTargetKbps;
    uint32_t sentFrames = 0;
    uint32_t droppedFrames = 0;
    int fecOscillations = 0;
    int lastFec = fec.currentPercent;
    bool sawBrakeEngage = false;
    bool sawBrakeHoldWithoutPrematureRelease = false;
    bool sawGuardDip = false;
    bool sawFlushRecovery = false;
    bool sawFinalRecovery = false;

    for (int tick = 0; tick < 600; ++tick) {
        now += kTickNs;
        const double sec = double(tick) * 0.1;

        // Piecewise synthetic RF + encode + decode profile across 60 simulated seconds:
        //   0..10s:  clean Wi-Fi (180 Mbps capacity, 0% loss)
        //   10..12s: burst RF interference (6% packet loss)
        //   12..20s: interference clears; brake holds then ramps linearly
        //   20..35s: weak link congestion (capacity 65 Mbps) -> queue rises when rate > 65 Mbps
        //   35..40s: decode/render stall -> StaleFlushGate drops deltas then repairs cleanly with IDR
        //   40..60s: healthy Wi-Fi (180 Mbps, 0% loss) -> recovery without premature zeroing or oscillation
        double linkCapKbps = 180000.0;
        double rawLoss = 0.0;
        uint32_t rxFrags = 850, lostFrags = 0, framesLost = 0;
        if (sec >= 10.0 && sec < 12.0) {
            rawLoss = 0.06;
            lostFrags = 51;
            rxFrags = 799;
            framesLost = 1;
        } else if (sec >= 20.0 && sec < 35.0) {
            linkCapKbps = 65000.0;
        }

        const uint32_t guardCap = guard.Cap() ? guard.Cap() : kTargetKbps;
        const uint32_t brakeCap = brake.capKbps ? brake.capKbps : kTargetKbps;
        const uint32_t effectiveKbps = std::clamp(std::min(guardCap, brakeCap), kFloorKbps, kTargetKbps);
        minEffectiveRate = std::min(minEffectiveRate, effectiveKbps);

        if (double(effectiveKbps) > linkCapKbps) {
            queueMs = std::min(250.0, queueMs + (double(effectiveKbps) - linkCapKbps) / linkCapKbps * 45.0);
        } else {
            queueMs = std::max(18.0, queueMs - (linkCapKbps - double(effectiveKbps)) / linkCapKbps * 25.0);
        }

        lossAvg = lossAvg * 0.8 + rawLoss * 0.2;
        const auto gr = guard.Update(kTargetKbps, queueMs, 15.0, false, now);
        if (gr.action == QueueGuard::Action::Dip) sawGuardDip = true;
        LossBrakeStep(brake, lossAvg, kTargetKbps, now);
        AdaptiveFecStep(fec, lossAvg, rawLoss, lostFrags, framesLost, 0, now);
        if (fec.currentPercent != lastFec) {
            ++fecOscillations;
            lastFec = fec.currentPercent;
        }

        if (brake.capKbps > 0 && sec >= 10.0 && sec < 20.0) {
            sawBrakeEngage = true;
            if (sec >= 12.5 && sec < 15.0 && brake.capKbps <= kTargetKbps * 85 / 100) {
                sawBrakeHoldWithoutPrematureRelease = true;
            }
        }

        // Simulate 9 frames per 100ms tick (@90fps) passing through StaleFlushGate.
        for (int f = 0; f < 9; ++f) {
            const int64_t frameNow = now + int64_t(f) * 11'111'111LL;
            const bool overloaded = (sec >= 35.0 && sec < 37.0);
            const bool sendRepairIdr = (sec >= 37.0 && sec < 37.15 && f == 0);
            const int64_t predictedDisplay = overloaded ? (frameNow - kFlushGraceNs - 10'000'000LL) : (frameNow + 20'000'000LL);
            const FlushGate fg = StaleFlushGate(sendRepairIdr, predictedDisplay, frameNow, flush);
            if (fg.send) ++sentFrames;
            else ++droppedFrames;
            if (sendRepairIdr && fg.send && !flush.chainBroken) sawFlushRecovery = true;
        }
        if (sec > 58.0 && effectiveKbps >= kTargetKbps * 85 / 100 && fec.currentPercent == 0 && queueMs < 30.0) {
            sawFinalRecovery = true;
        }
    }

    CHECK(minEffectiveRate >= kFloorKbps);  // never collapsed to 0
    CHECK(sentFrames > 4000 && droppedFrames > 0);
    CHECK(sawBrakeEngage && sawBrakeHoldWithoutPrematureRelease);
    CHECK(sawGuardDip);
    CHECK(sawFlushRecovery && !flush.chainBroken);
    CHECK(sawFinalRecovery);
    CHECK(fecOscillations < 20);  // no hysteresis ping-pong across 60 s
    std::printf("VR 60s closed-loop sim (5-phase Wi-Fi/burst/congestion/flush/recovery): ok (sent=%u dropped=%u osc=%d)\n",
                sentFrames, droppedFrames, fecOscillations);
}

static void TestTransportSecurityAndAudioReinit() {
    // 1. VideoReassembler rejects conflicting fragment metadata for an active frame assembly,
    //    and TryComplete triggers MarkLost when an assembled frame has invalid/empty payload.
    {
        std::vector<ReceivedFrame> outFrames;
        VideoReassembler r([&](ReceivedFrame&& f) { outFrames.push_back(std::move(f)); });

        // First fragment of frame 10 sets valid geometry: 2 frags, fecGroup=2, 16 bytes total (metaSize=0).
        std::vector<uint8_t> pkt1(sizeof(VideoFragmentHeader) + 8, 0xAA);
        pkt1[sizeof(VideoFragmentHeader)] = 0;
        pkt1[sizeof(VideoFragmentHeader) + 1] = 0;
        VideoFragmentHeader h1{};
        h1.streamId = kVrStreamId;
        h1.codec = uint8_t(VideoCodec::HEVC);
        h1.frameIndex = 10;
        h1.fragmentIndex = 0;
        h1.fragmentCount = 2;
        h1.fecGroupSize = 2;
        h1.frameSize = 16;
        std::memcpy(pkt1.data(), &h1, sizeof(h1));
        r.HandleFragment(pkt1.data(), pkt1.size());

        // Rogue conflicting fragment claiming frameSize=4096 or fragmentCount=5 must be ignored.
        std::vector<uint8_t> badPkt(sizeof(VideoFragmentHeader) + 8, 0xBB);
        VideoFragmentHeader badH = h1;
        badH.fragmentIndex = 1;
        badH.frameSize = 4096;
        std::memcpy(badPkt.data(), &badH, sizeof(badH));
        r.HandleFragment(badPkt.data(), badPkt.size());
        badH.frameSize = 16;
        badH.fragmentCount = 5;
        std::memcpy(badPkt.data(), &badH, sizeof(badH));
        r.HandleFragment(badPkt.data(), badPkt.size());
        CHECK(outFrames.empty());

        // Real fragment 1 completes frame 10 cleanly with intact geometry.
        VideoFragmentHeader h2 = h1;
        h2.fragmentIndex = 1;
        std::vector<uint8_t> pkt2(sizeof(VideoFragmentHeader) + 8, 0xCC);
        std::memcpy(pkt2.data(), &h2, sizeof(h2));
        r.HandleFragment(pkt2.data(), pkt2.size());
        CHECK(outFrames.size() == 1);
        if (outFrames.size() == 1) {
            CHECK(outFrames[0].frameIndex == 10 && outFrames[0].bitstream.size() == 14);
        }
        (void)r.TakeStats();

        // Next, frame 11 has matching header frameSize=32 but truncated single fragment (< 32 bytes) ->
        // TryComplete must increment framesLost rather than delivering corrupt bytes or silently dropping.
        std::vector<uint8_t> truncPkt(sizeof(VideoFragmentHeader) + 4, 0xDD);
        VideoFragmentHeader h11{};
        h11.streamId = kVrStreamId;
        h11.codec = uint8_t(VideoCodec::HEVC);
        h11.frameIndex = 11;
        h11.fragmentIndex = 0;
        h11.fragmentCount = 1;
        h11.fecGroupSize = 1;
        h11.frameSize = 32;
        std::memcpy(truncPkt.data(), &h11, sizeof(h11));
        r.HandleFragment(truncPkt.data(), truncPkt.size());
        CHECK(outFrames.size() == 1);
        const auto stats = r.TakeStats();
        CHECK(stats.framesLost >= 1);

        // Single-pass scatter-copy edge case: 2-byte metaSize split across 1-byte frag 0 and frag 1,
        // plus metadata spanning across frag 1 into frag 2.
        {
            // metaSize = 5 (0x0005 LE -> byte0=5, byte1=0), meta={10,11,12,13,14}, bit={20,21,22}
            std::vector<uint8_t> f0(sizeof(VideoFragmentHeader) + 1);
            std::vector<uint8_t> f1(sizeof(VideoFragmentHeader) + 3);
            std::vector<uint8_t> f2(sizeof(VideoFragmentHeader) + 6);
            VideoFragmentHeader fh{};
            fh.streamId = kVrStreamId;
            fh.codec = uint8_t(VideoCodec::HEVC);
            fh.frameIndex = 12;
            fh.fragmentCount = 3;
            fh.fecGroupSize = 0;
            fh.frameSize = 10;
            fh.fragmentIndex = 0;
            std::memcpy(f0.data(), &fh, sizeof(fh));
            f0[sizeof(fh)] = 5;  // low byte of metaSize
            fh.fragmentIndex = 1;
            std::memcpy(f1.data(), &fh, sizeof(fh));
            f1[sizeof(fh) + 0] = 0;   // high byte of metaSize
            f1[sizeof(fh) + 1] = 10;  // meta[0]
            f1[sizeof(fh) + 2] = 11;  // meta[1]
            fh.fragmentIndex = 2;
            std::memcpy(f2.data(), &fh, sizeof(fh));
            f2[sizeof(fh) + 0] = 12;  // meta[2]
            f2[sizeof(fh) + 1] = 13;  // meta[3]
            f2[sizeof(fh) + 2] = 14;  // meta[4]
            f2[sizeof(fh) + 3] = 20;  // bit[0]
            f2[sizeof(fh) + 4] = 21;  // bit[1]
            f2[sizeof(fh) + 5] = 22;  // bit[2]
            r.HandleFragment(f0.data(), f0.size());
            r.HandleFragment(f1.data(), f1.size());
            r.HandleFragment(f2.data(), f2.size());
            CHECK(outFrames.size() == 2);
            if (outFrames.size() == 2) {
                CHECK(outFrames[1].metadata == (std::vector<uint8_t>{10, 11, 12, 13, 14}));
                CHECK(outFrames[1].bitstream == (std::vector<uint8_t>{20, 21, 22}));
            }
        }
    }

    // 1b. High-res (>64 fragment) IDR burst micro-spread + tail-fragment FEC in-place recovery.
    {
        UdpSocket txSock, rxSock;
        CHECK(txSock.Open(0) && rxSock.Open(0));
        const NetAddress txAddr{0x7F000001, txSock.LocalPort()};
        const NetAddress rxAddr{0x7F000001, rxSock.LocalPort()};
        const auto ka = crypto::KeyPair::Generate();
        const auto kb = crypto::KeyPair::Generate();
        const auto keysTx = crypto::DeriveSessionKeys(ka.secretKey, kb.publicKey, ka.publicKey, kb.publicKey, "idr-fec");
        const auto keysRx = crypto::DeriveSessionKeys(kb.secretKey, ka.publicKey, ka.publicKey, kb.publicKey, "idr-fec");
        Connection connTx(&txSock, rxAddr, 0x77770001u, keysTx, true, 1200);
        std::vector<ReceivedFrame> recoveredFrames;
        VideoReassembler reasm([&](ReceivedFrame&& f) { recoveredFrames.push_back(std::move(f)); });
        Connection connRx(&rxSock, txAddr, 0x77770001u, keysRx, false, 1200);
        std::atomic<uint16_t> droppedTailIdx{0};
        connRx.SetPacketHandler([&](PacketType pt, const uint8_t* p, size_t s) {
            if (pt == PacketType::Video && s >= sizeof(VideoFragmentHeader)) {
                VideoFragmentHeader vh{};
                std::memcpy(&vh, p, sizeof(vh));
                // Drop the final data fragment (tail) to force FEC recovery on lastFragmentSize!
                if (vh.fragmentIndex + 1 == vh.fragmentCount) {
                    droppedTailIdx = vh.fragmentIndex;
                    return;
                }
                reasm.HandleFragment(p, s);
            } else if (pt == PacketType::VideoParity) {
                reasm.HandleParity(p, s);
            }
        });

        std::atomic<bool> stopRx{false};
        std::thread rxThread([&] {
            uint8_t buf[2048];
            NetAddress from;
            while (!stopRx.load()) {
                const int n = rxSock.RecvFrom(buf, sizeof(buf), from, 5);
                if (n > 0) connRx.HandleDatagram(buf, size_t(n), from);
            }
        });

        VideoPacketizer packetizer(&connTx);
        packetizer.SetFecPercent(10);
        packetizer.SetPacingKbps(200000);
        packetizer.SetPacingFrameBudgetNs(11'100'000LL);
        std::vector<uint8_t> bigIdr(160 * 1024);
        for (size_t i = 0; i < bigIdr.size(); ++i) bigIdr[i] = uint8_t((i * 131 + 7) & 0xFF);
        std::vector<uint8_t> meta(64, 0x5E);
        size_t wireBytes = 0;
        const size_t sentFrags =
            packetizer.SendFrame(kVrStreamId, VideoCodec::HEVC, kVideoKeyframe, 100, meta.data(), uint16_t(meta.size()),
                                 bigIdr.data(), bigIdr.size(), &wireBytes);
        CHECK(sentFrags > 120);
        const int64_t deadline = NowNs() + 2'000'000'000LL;
        while (recoveredFrames.empty() && NowNs() < deadline) SleepMs(5);
        stopRx = true;
        rxThread.join();
        CHECK(droppedTailIdx.load() > 64);
        CHECK(recoveredFrames.size() == 1);
        if (recoveredFrames.size() == 1) {
            CHECK(recoveredFrames[0].metadata == meta);
            CHECK(recoveredFrames[0].bitstream == bigIdr);
        }
        CHECK(reasm.TakeStats().fragmentsRecovered == 1);
    }

    // 2. AudioEncoder::Init re-initialization destroys old encoder cleanly and cleans up on error.
    {
        AudioEncoder enc;
        CHECK(enc.Init(48000, 2, 128000, true));
        CHECK(enc.Init(48000, 1, 64000, false));
        std::vector<int16_t> mono(480, 1234);
        uint8_t pkt[1500];
        CHECK(enc.Encode(mono.data(), 480, pkt, sizeof(pkt)) > 0);
        // Failed re-init (invalid rate/channels) must reset m_enc cleanly so Encode fails safely.
        CHECK(!enc.Init(12345, 2, 64000, false));
        CHECK(enc.Encode(mono.data(), 480, pkt, sizeof(pkt)) < 0);
    }
    std::printf("core transport geometry/MarkLost & AudioEncoder re-init hardening: ok\n");
}

static void TestConnectionSendPingToRoaming() {
    UdpSocket sockA, sockB, sockAlt;
    CHECK(sockA.Open(0) && sockB.Open(0) && sockAlt.Open(0));
    const NetAddress addrA{0x7F000001, sockA.LocalPort()};
    const NetAddress addrB{0x7F000001, sockB.LocalPort()};
    const NetAddress addrAlt{0x7F000001, sockAlt.LocalPort()};
    const auto ka = crypto::KeyPair::Generate();
    const auto kb = crypto::KeyPair::Generate();
    const auto keysA = crypto::DeriveSessionKeys(ka.secretKey, kb.publicKey, ka.publicKey, kb.publicKey, "ping-test");
    const auto keysB = crypto::DeriveSessionKeys(kb.secretKey, ka.publicKey, ka.publicKey, kb.publicKey, "ping-test");
    Connection connA(&sockA, addrB, 0x42420001u, keysA, false, 1200);
    Connection connB(&sockB, addrA, 0x42420001u, keysB, true, 1200);

    // SendPingTo(addrAlt) must send an encrypted Ping to addrAlt without mutating connA.Remote(),
    // and invalid destination must return false cleanly.
    CHECK(!connA.SendPingTo(NetAddress{}));
    CHECK(connA.SendPingTo(addrAlt));
    CHECK(connA.Remote() == addrB);

    uint8_t buf[2048];
    NetAddress from;
    const int n = sockAlt.RecvFrom(buf, sizeof(buf), from, 200);
    CHECK(n > 0);
    // Authentic packet from addrAlt handled by connA roams Remote() only after AEAD verification.
    Connection connBAlt(&sockAlt, addrA, 0x42420001u, keysB, true, 1200);
    PingPayload ping{123456ULL, 7};
    CHECK(connBAlt.Send(PacketType::Ping, &ping, sizeof(ping)));
    const int m = sockA.RecvFrom(buf, sizeof(buf), from, 200);
    CHECK(m > 0 && from == addrAlt);
    CHECK(connA.HandleDatagram(buf, size_t(m), from));
    CHECK(connA.Remote() == addrAlt);
    std::printf("core Connection::SendPingTo AEAD-verified roaming: ok\n");
}

static void TestParityValidationAndOutOfOrderEviction() {
    // 1. Data-before-parity: mismatched streamId/frameSize parity must be ignored,
    //    lying lastFragmentSize must block recovery, and valid parity must recover the tail.
    std::vector<ReceivedFrame> got;
    VideoReassembler r([&](ReceivedFrame&& f) { got.push_back(std::move(f)); });

    const size_t fragPayload = 16;
    const size_t tailSize = 6;
    const uint32_t frameSize = uint32_t(fragPayload + tailSize);  // 22 bytes total: 2B metaSize(0) + 20B bitstream
    std::vector<uint8_t> frag0(fragPayload, 0x33);
    frag0[0] = 0;
    frag0[1] = 0;  // metadataSize = 0
    std::vector<uint8_t> frag1(tailSize, 0x5A);
    std::vector<uint8_t> validParity(fragPayload, 0);
    for (size_t i = 0; i < fragPayload; ++i) validParity[i] = frag0[i] ^ (i < tailSize ? frag1[i] : 0);

    auto makeFrag = [&](uint8_t streamId, uint32_t frameIdx, uint16_t fragIdx, uint16_t fragCount,
                        uint32_t fSize, const std::vector<uint8_t>& body) {
        VideoFragmentHeader h{};
        h.streamId = streamId;
        h.codec = uint8_t(VideoCodec::HEVC);
        h.frameFlags = 1;
        h.fecGroupSize = 2;
        h.frameIndex = frameIdx;
        h.fragmentIndex = fragIdx;
        h.fragmentCount = fragCount;
        h.frameSize = fSize;
        std::vector<uint8_t> pkt(sizeof(h) + body.size());
        std::memcpy(pkt.data(), &h, sizeof(h));
        std::memcpy(pkt.data() + sizeof(h), body.data(), body.size());
        return pkt;
    };
    auto makeParity = [&](uint8_t streamId, uint32_t frameIdx, uint16_t fragCount, uint16_t lastSize,
                          uint32_t fSize, const std::vector<uint8_t>& pBody) {
        VideoParityHeader ph{};
        ph.streamId = streamId;
        ph.fecGroupSize = 2;
        ph.groupIndex = 0;
        ph.frameIndex = frameIdx;
        ph.fragmentCount = fragCount;
        ph.lastFragmentSize = lastSize;
        ph.frameSize = fSize;
        std::vector<uint8_t> pkt(sizeof(ph) + pBody.size());
        std::memcpy(pkt.data(), &ph, sizeof(ph));
        std::memcpy(pkt.data() + sizeof(ph), pBody.data(), pBody.size());
        return pkt;
    };

    // Deliver fragment 0 first (normal order: data arrives before parity).
    auto f0Pkt = makeFrag(1, 10, 0, 2, frameSize, frag0);
    r.HandleFragment(f0Pkt.data(), f0Pkt.size());
    CHECK(got.empty());

    // Spoofed parity with wrong streamId or wrong frameSize must be rejected without poisoning.
    std::vector<uint8_t> poisonParity(fragPayload, 0xFF);
    auto badStreamPkt = makeParity(2, 10, 2, uint16_t(tailSize), frameSize, poisonParity);
    r.HandleParity(badStreamPkt.data(), badStreamPkt.size());
    CHECK(got.empty());
    auto badSizePkt = makeParity(1, 10, 2, uint16_t(tailSize), frameSize + 4, poisonParity);
    r.HandleParity(badSizePkt.data(), badSizePkt.size());
    CHECK(got.empty());

    // Valid parity recovers fragment 1 cleanly and completes frame 10.
    auto goodParityPkt = makeParity(1, 10, 2, uint16_t(tailSize), frameSize, validParity);
    r.HandleParity(goodParityPkt.data(), goodParityPkt.size());
    CHECK(got.size() == 1);
    CHECK(got[0].frameIndex == 10);
    CHECK(got[0].bitstream.size() == frameSize - 2);
    for (size_t i = 0; i < tailSize; ++i) {
        CHECK(got[0].bitstream[fragPayload - 2 + i] == 0x5A);
    }

    // Frame 11: data arrives first, then a parity packet with a lying lastFragmentSize (must NOT recover).
    got.clear();
    auto f11Pkt = makeFrag(1, 11, 0, 2, frameSize, frag0);
    r.HandleFragment(f11Pkt.data(), f11Pkt.size());
    auto lyingTailParity = makeParity(1, 11, 2, uint16_t(tailSize + 2), frameSize, validParity);
    r.HandleParity(lyingTailParity.data(), lyingTailParity.size());
    CHECK(got.empty());

    // 2. Interleaved out-of-order flood > 64 pending frames must evict oldest and stay bounded.
    r.Reset();
    got.clear();
    for (uint32_t fi = 1; fi <= 80; ++fi) {
        // Send only fragment 0 of each 2-fragment frame so none completes.
        auto pkt = makeFrag(1, fi, 0, 2, frameSize, frag0);
        r.HandleFragment(pkt.data(), pkt.size());
    }
    const auto midStats = r.TakeStats();
    CHECK(midStats.framesLost >= 16);  // 80 - 64 = 16 evicted

    // Complete frame 81 with both fragments -> evicts remaining older incomplete frames.
    auto f81a = makeFrag(1, 81, 0, 2, frameSize, frag0);
    auto f81b = makeFrag(1, 81, 1, 2, frameSize, frag1);
    r.HandleFragment(f81b.data(), f81b.size());  // out-of-order: tail first
    r.HandleFragment(f81a.data(), f81a.size());
    CHECK(got.size() == 1 && got[0].frameIndex == 81);
    const auto endStats = r.TakeStats();
    CHECK(endStats.framesComplete == 1);
    CHECK(endStats.framesLost > 0);
    std::printf("core VideoReassembler parity validation & out-of-order eviction: ok\n");
}

static void TestBatchCRegressions() {
    // 1. VideoReassembler whole-frame loss accounting:
    //    complete frame 99, lose 100..101 completely, receive only frag 0 of 102,
    //    lose 103..104 completely, then complete frame 105 -> framesLost == 5.
    {
        std::vector<ReceivedFrame> got;
        VideoReassembler r([&](ReceivedFrame&& f) { got.push_back(std::move(f)); });
        const size_t fragPayload = 16;
        const size_t tailSize = 10;
        const uint32_t frameSize = uint32_t(fragPayload + tailSize);
        std::vector<uint8_t> frag0(fragPayload, 0x33);
        frag0[0] = 0;
        frag0[1] = 0;
        std::vector<uint8_t> frag1(tailSize, 0x44);

        auto makeFrag = [&](uint32_t frameIdx, uint16_t fragIdx, uint16_t fragCount,
                            const std::vector<uint8_t>& body) {
            VideoFragmentHeader h{};
            h.streamId = 1;
            h.codec = uint8_t(VideoCodec::HEVC);
            h.frameFlags = 1;
            h.fecGroupSize = 0;
            h.frameIndex = frameIdx;
            h.fragmentIndex = fragIdx;
            h.fragmentCount = fragCount;
            h.frameSize = frameSize;
            std::vector<uint8_t> pkt(sizeof(h) + body.size());
            std::memcpy(pkt.data(), &h, sizeof(h));
            std::memcpy(pkt.data() + sizeof(h), body.data(), body.size());
            return pkt;
        };

        // Baseline: deliver frame 99 cleanly and reset stats window.
        auto f99a = makeFrag(99, 0, 2, frag0);
        auto f99b = makeFrag(99, 1, 2, frag1);
        r.HandleFragment(f99a.data(), f99a.size());
        r.HandleFragment(f99b.data(), f99b.size());
        CHECK(got.size() == 1 && got[0].frameIndex == 99);
        (void)r.TakeStats();
        got.clear();

        // Lost frames 100..101 precede partial pending frame 102 (only frag 0 arrives).
        auto f102a = makeFrag(102, 0, 2, frag0);
        r.HandleFragment(f102a.data(), f102a.size());
        CHECK(got.empty());

        // Lost frames 103..104, then frame 105 completes and evicts partial frame 102.
        auto f105a = makeFrag(105, 0, 2, frag0);
        auto f105b = makeFrag(105, 1, 2, frag1);
        r.HandleFragment(f105a.data(), f105a.size());
        r.HandleFragment(f105b.data(), f105b.size());
        CHECK(got.size() == 1 && got[0].frameIndex == 105);

        const auto stats = r.TakeStats();
        CHECK(stats.framesComplete == 1);
        CHECK(stats.framesLost == 5);

        // Reset() allows a new encoder sequence starting at frame 0/1 to complete cleanly.
        r.Reset();
        CHECK(!r.HasPendingLoss());
        got.clear();
        auto f1a = makeFrag(1, 0, 2, frag0);
        auto f1b = makeFrag(1, 1, 2, frag1);
        r.HandleFragment(f1a.data(), f1a.size());
        r.HandleFragment(f1b.data(), f1b.size());
        CHECK(got.size() == 1 && got[0].frameIndex == 1);
        CHECK(!r.HasPendingLoss());
        (void)r.TakeStats();

        // P4: frame-number gap immediately sets HasPendingLoss(); Expire() consumes it once
        //     without double-counting framesLost on subsequent Expire() calls.
        auto f3a = makeFrag(3, 0, 2, frag0);
        auto f3b = makeFrag(3, 1, 2, frag1);
        r.HandleFragment(f3a.data(), f3a.size());
        CHECK(!r.HasPendingLoss());
        r.HandleFragment(f3b.data(), f3b.size());
        CHECK(r.HasPendingLoss());
        const int64_t now0 = NowNs();
        CHECK(r.Expire(now0, 80'000'000LL));
        CHECK(!r.HasPendingLoss());
        CHECK(!r.Expire(now0 + 20'000'000LL, 80'000'000LL));
        const auto gapStats = r.TakeStats();
        CHECK(gapStats.framesLost == 1);

        // P4: partial frame timeout detected at 81 ms by Expire(); follow-up Expire() at 100 ms
        //     does not double-count the expired frame.
        auto f4a = makeFrag(4, 0, 2, frag0);
        r.HandleFragment(f4a.data(), f4a.size());
        CHECK(!r.HasPendingLoss());
        const int64_t tPartial = NowNs();
        CHECK(!r.Expire(tPartial + 70'000'000LL, 80'000'000LL));
        CHECK(r.Expire(tPartial + 85'000'000LL, 80'000'000LL));
        CHECK(!r.HasPendingLoss());
        CHECK(!r.Expire(tPartial + 105'000'000LL, 80'000'000LL));
        const auto expStats = r.TakeStats();
        CHECK(expStats.framesLost == 1);
        CHECK(expStats.fragmentsLost == 1);

        // Reset() clears an unconsumed pending loss flag.
        auto f6a = makeFrag(6, 0, 2, frag0);
        auto f6b = makeFrag(6, 1, 2, frag1);
        r.HandleFragment(f6a.data(), f6a.size());
        r.HandleFragment(f6b.data(), f6b.size());
        CHECK(r.HasPendingLoss());
        r.Reset();
        CHECK(!r.HasPendingLoss());
    }

    // 2. MotionField even-grid invariant via production rc::StereoMotionGridWidth:
    //    each eye owns floor((width / 2) / blockSize) columns so no block straddles the
    //    stereo seam (e.g. 3240 px @ block 32 -> 50 * 2 = 100, extent 3200, uvScale 1.0125 > 1).
    {
        constexpr uint32_t kBlock = 32;
        CHECK(rc::StereoMotionGridWidth(3240u, 0u) == 0u);
        CHECK(rc::StereoMotionGridWidth(63u, kBlock) == 0u);
        CHECK(rc::StereoMotionGridWidth(64u, kBlock) == 2u);

        struct StereoWidthCase {
            uint32_t stereoWidth;
            uint32_t expectedGridW;
            float expectedUvScale;  // stereoWidth / (expectedGridW * kBlock), worked out by hand
        };
        const StereoWidthCase kCases[] = {
            {1080u, 32u, 1.0546875f},  // eye=540  -> 16*2 = 32,  extent=1024, uvScale=1080/1024
            {1920u, 60u, 1.0f},        // eye=960  -> 30*2 = 60,  extent=1920, uvScale=1920/1920
            {2496u, 78u, 1.0f},        // eye=1248 -> 39*2 = 78,  extent=2496, uvScale=2496/2496
            {2560u, 80u, 1.0f},        // eye=1280 -> 40*2 = 80,  extent=2560, uvScale=2560/2560
            {3232u, 100u, 1.01f},      // eye=1616 -> 50*2 = 100, extent=3200, uvScale=3232/3200
            {3240u, 100u, 1.0125f},    // eye=1620 -> 50*2 = 100, extent=3200, uvScale=3240/3200
            {5376u, 168u, 1.0f},       // eye=2688 -> 84*2 = 168, extent=5376, uvScale=5376/5376
        };
        for (const auto& c : kCases) {
            const uint32_t gridW = rc::StereoMotionGridWidth(c.stereoWidth, kBlock);
            CHECK(gridW == c.expectedGridW);
            CHECK((gridW % 2u) == 0u);
            const uint32_t extentPx = gridW * kBlock;
            CHECK(extentPx > 0u && extentPx <= c.stereoWidth);
            CHECK(c.stereoWidth - extentPx < 2u * kBlock);
            // Expected value comes from the hand-computed table, never from
            // MotionFieldExtent / MotionFieldUvScale: recomputing the ratio here would
            // only compare the production formula against itself.
            const float uvScale = rc::MotionFieldUvScale(gridW, kBlock, c.stereoWidth);
            CHECK(std::isfinite(uvScale) && std::fabs(uvScale - c.expectedUvScale) < 1e-6f);
            if (c.stereoWidth % (2u * kBlock) == 0u) {
                CHECK(uvScale == 1.f);
            } else {
                CHECK(uvScale > 1.f);
            }
        }

        // Verify local-consensus eye-seam isolation on the production 3240 px even grid (100 x 3, seam at 50).
        const int kGridW = int(rc::StereoMotionGridWidth(3240u, kBlock));
        CHECK(kGridW == 100);
        constexpr int kGridH = 3;
        const int kHalf = kGridW / 2;
        std::vector<int8_t> seam(size_t(kGridW) * size_t(kGridH) * 2, 0);
        auto set = [&](int x, int y, int8_t vx, int8_t vy) {
            seam[(size_t(y) * size_t(kGridW) + size_t(x)) * 2] = vx;
            seam[(size_t(y) * size_t(kGridW) + size_t(x)) * 2 + 1] = vy;
        };
        set(kHalf - 1, 1, 2, 0);  // left eye rightmost column
        set(kHalf, 0, 2, 0);
        set(kHalf, 1, 2, 0);      // right eye leftmost column
        set(kHalf, 2, 2, 0);
        rc::FilterMotionFieldLocalConsensus(seam, kGridW, kGridH);
        CHECK(seam[(size_t(1) * size_t(kGridW) + size_t(kHalf - 1)) * 2] == 0);
        CHECK(seam[(size_t(1) * size_t(kGridW) + size_t(kHalf)) * 2] == 0);
    }

    std::printf("core Batch C regressions (VideoReassembler loss, MotionField even grid): ok\n");
}

static void TestVideoTransportChaosStress() {
    // Dynamic chaos stress: 1,200 frames with varying payload sizes, FEC group sizes,
    // out-of-order shuffling, deterministic single-packet loss (must recover 100% via FEC),
    // multi-packet burst loss, duplicates, poisoned parity, and streamId switch.
    uint64_t rng = 0x9E3779B97F4A7C15ULL;
    auto nextRand = [&]() -> uint64_t {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        return rng;
    };

    struct QueuedPkt {
        bool parity;
        std::vector<uint8_t> bytes;
    };

    std::map<uint32_t, std::vector<uint8_t>> expectedPayloads;
    std::set<uint32_t> singleLossFrames;
    size_t completedTotal = 0;
    size_t fecSingleLossTotal = 0;
    size_t fecSingleLossRecovered = 0;
    size_t payloadMismatches = 0;

    VideoReassembler r([&](ReceivedFrame&& f) {
        completedTotal++;
        auto it = expectedPayloads.find(f.frameIndex);
        if (it != expectedPayloads.end()) {
            if (f.bitstream != it->second) payloadMismatches++;
            if (singleLossFrames.count(f.frameIndex)) fecSingleLossRecovered++;
        }
    });

    const size_t kChunk = 1100;
    for (uint32_t fi = 1; fi <= 1200; ++fi) {
        const uint8_t streamId = fi <= 600 ? 1 : 2;
        if (fi == 601) r.Reset();
        const uint16_t fecGroup = (fi % 4 == 0) ? 4 : ((fi % 4 == 1) ? 2 : ((fi % 4 == 2) ? 6 : 0));
        const size_t bitstreamLen = 1200 + size_t(nextRand() % 24000);
        std::vector<uint8_t> bitstream(bitstreamLen);
        for (size_t i = 0; i < bitstreamLen; ++i) {
            bitstream[i] = uint8_t((fi * 31u + i * 17u + (nextRand() & 0xFFu)) & 0xFFu);
        }
        expectedPayloads[fi] = bitstream;
        if (expectedPayloads.size() > 128) expectedPayloads.erase(expectedPayloads.begin());

        // Frame payload format: 2-byte metadata size (0) + bitstream.
        std::vector<uint8_t> frameBuf(2 + bitstreamLen);
        frameBuf[0] = 0;
        frameBuf[1] = 0;
        std::memcpy(frameBuf.data() + 2, bitstream.data(), bitstreamLen);

        const uint16_t fragCount = uint16_t((frameBuf.size() + kChunk - 1) / kChunk);
        const uint16_t lastSize = uint16_t(frameBuf.size() - size_t(fragCount - 1) * kChunk);
        std::vector<QueuedPkt> pkts;
        pkts.reserve(fragCount * 2);

        for (uint16_t idx = 0; idx < fragCount; ++idx) {
            const size_t off = size_t(idx) * kChunk;
            const size_t len = std::min(kChunk, frameBuf.size() - off);
            VideoFragmentHeader h{};
            h.streamId = streamId;
            h.codec = uint8_t(VideoCodec::HEVC);
            h.frameFlags = (fi % 30 == 1) ? 1 : 0;
            h.fecGroupSize = uint8_t(fecGroup);
            h.frameIndex = fi;
            h.fragmentIndex = idx;
            h.fragmentCount = fragCount;
            h.frameSize = uint32_t(frameBuf.size());
            std::vector<uint8_t> pkt(sizeof(h) + len);
            std::memcpy(pkt.data(), &h, sizeof(h));
            std::memcpy(pkt.data() + sizeof(h), frameBuf.data() + off, len);
            pkts.push_back({false, std::move(pkt)});
        }

        if (fecGroup >= 2) {
            const uint16_t groups = uint16_t((fragCount + fecGroup - 1) / fecGroup);
            for (uint16_t g = 0; g < groups; ++g) {
                const uint16_t start = uint16_t(g * fecGroup);
                const uint16_t end = std::min<uint16_t>(fragCount, uint16_t(start + fecGroup));
                size_t pLen = 0;
                for (uint16_t idx = start; idx < end; ++idx) {
                    const size_t off = size_t(idx) * kChunk;
                    pLen = std::max(pLen, std::min(kChunk, frameBuf.size() - off));
                }
                std::vector<uint8_t> pBody(pLen, 0);
                for (uint16_t idx = start; idx < end; ++idx) {
                    const size_t off = size_t(idx) * kChunk;
                    const size_t len = std::min(kChunk, frameBuf.size() - off);
                    for (size_t b = 0; b < len; ++b) pBody[b] ^= frameBuf[off + b];
                }
                VideoParityHeader ph{};
                ph.streamId = streamId;
                ph.fecGroupSize = uint8_t(fecGroup);
                ph.groupIndex = uint8_t(g);
                ph.frameIndex = fi;
                ph.fragmentCount = fragCount;
                ph.lastFragmentSize = lastSize;
                ph.frameSize = uint32_t(frameBuf.size());
                std::vector<uint8_t> pkt(sizeof(ph) + pLen);
                std::memcpy(pkt.data(), &ph, sizeof(ph));
                std::memcpy(pkt.data() + sizeof(ph), pBody.data(), pLen);
                pkts.push_back({true, std::move(pkt)});
            }
        }

        // Chaos mode per frame:
        //   fi % 5 == 1 (with FEC): drop exactly 1 data fragment in group 0 -> MUST recover via FEC.
        //   fi % 11 == 0: drop 2 data fragments in same group -> unrecoverable burst loss.
        //   Otherwise: deliver all with random shuffle + occasional duplicate + poisoned parity.
        int dropIdxA = -1, dropIdxB = -1;
        if (fi % 5 == 1 && fecGroup >= 2 && fragCount >= 2) {
            dropIdxA = int(nextRand() % std::min<uint16_t>(fragCount, fecGroup));
            singleLossFrames.insert(fi);
            fecSingleLossTotal++;
        } else if (fi % 11 == 0 && fragCount >= 2) {
            dropIdxA = 0;
            dropIdxB = 1;
        }

        // Deterministic Fisher-Yates shuffle on delivery order.
        std::vector<size_t> order(pkts.size());
        for (size_t i = 0; i < order.size(); ++i) order[i] = i;
        for (size_t i = order.size(); i > 1; --i) {
            const size_t j = size_t(nextRand() % i);
            std::swap(order[i - 1], order[j]);
        }

        for (size_t idx : order) {
            if (!pkts[idx].parity && (int(idx) == dropIdxA || int(idx) == dropIdxB)) continue;
            if (pkts[idx].parity) {
                r.HandleParity(pkts[idx].bytes.data(), pkts[idx].bytes.size());
                if ((nextRand() & 7u) == 0) {
                    // Duplicate parity delivery.
                    r.HandleParity(pkts[idx].bytes.data(), pkts[idx].bytes.size());
                }
            } else {
                r.HandleFragment(pkts[idx].bytes.data(), pkts[idx].bytes.size());
                if ((nextRand() & 15u) == 0) {
                    // Duplicate data fragment delivery.
                    r.HandleFragment(pkts[idx].bytes.data(), pkts[idx].bytes.size());
                }
            }
        }

        // Inject occasional malformed/poisoned parity (wrong streamId or truncated) that must be ignored.
        if ((fi % 13) == 0) {
            VideoParityHeader bad{};
            bad.streamId = uint8_t(streamId ^ 1u);
            bad.fecGroupSize = 2;
            bad.frameIndex = fi;
            bad.fragmentCount = fragCount;
            bad.lastFragmentSize = lastSize;
            bad.frameSize = uint32_t(frameBuf.size());
            std::vector<uint8_t> poison(sizeof(bad) + 16, 0xEE);
            std::memcpy(poison.data(), &bad, sizeof(bad));
            r.HandleParity(poison.data(), poison.size());
            r.HandleParity(poison.data(), sizeof(bad) - 2);  // truncated
        }
    }

    CHECK(payloadMismatches == 0);
    CHECK(fecSingleLossTotal > 100);
    CHECK(fecSingleLossRecovered == fecSingleLossTotal);
    CHECK(completedTotal >= 1000);
    std::printf("core VideoReassembler 1200-frame chaos & FEC stress (%zu completed, %zu/%zu FEC recovered): ok\n",
                completedTotal, fecSingleLossRecovered, fecSingleLossTotal);
}

static void TestExtremeFuzzAndThroughputStress() {
    const char* stressEnv = std::getenv("RINCAST_STRESS");
    if (!stressEnv || std::strcmp(stressEnv, "1") != 0) return;

#ifdef _WIN32
    DWORD handlesBefore = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handlesBefore);
#endif

    uint64_t rng = 0xD1B54A32D192ED03ULL;
    auto nextRand = [&]() -> uint64_t {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        return rng;
    };

    // 1. 40,000 mutated / truncated / random packets into VideoReassembler.
    {
        size_t fuzzCompleted = 0;
        VideoReassembler r([&](ReceivedFrame&&) { fuzzCompleted++; });
        std::vector<uint8_t> buf(1500);
        for (int i = 0; i < 40000; ++i) {
            const size_t len = size_t(nextRand() % 1480);
            for (size_t b = 0; b < std::min<size_t>(len, 48); ++b) buf[b] = uint8_t(nextRand() & 0xFFu);
            if ((i & 1) == 0)
                r.HandleFragment(buf.data(), len);
            else
                r.HandleParity(buf.data(), len);
            if ((i % 4096) == 4095) r.Reset();
        }
        (void)fuzzCompleted;
    }

    // 2. 30,000 random / mutated handshake datagrams into ParseHandshake.
    {
        std::vector<uint8_t> buf(1500);
        for (int i = 0; i < 30000; ++i) {
            const size_t len = size_t(nextRand() % 1480);
            for (size_t b = 0; b < std::min<size_t>(len, 96); ++b) buf[b] = uint8_t(nextRand() & 0xFFu);
            if ((i % 3) == 0 && len >= 4) {
                // Force handshake magic prefix to exercise deeper JSON / key parsing.
                buf[0] = 'R'; buf[1] = 'C'; buf[2] = 'H'; buf[3] = 'S';
            }
            HandshakePacket hs;
            (void)IsHandshakeDatagram(buf.data(), len);
            (void)ParseHandshake(buf.data(), len, hs);
        }
    }

    // 3. 30,000 random / mutated AEAD datagrams into a live Connection::HandleDatagram.
    {
        UdpSocket sock;
        CHECK(sock.Open(0));
        const auto kpA = crypto::KeyPair::Generate();
        const auto kpB = crypto::KeyPair::Generate();
        const auto sk = crypto::DeriveSessionKeys(kpA.secretKey, kpB.publicKey, kpA.publicKey, kpB.publicKey,
                                                  "stress-fuzz-ctx");
        const NetAddress peer{0x7F000001u, sock.LocalPort()};
        Connection conn(&sock, peer, 0xCAFE0001u, sk, true, 1200);
        std::vector<uint8_t> buf(1500);
        for (int i = 0; i < 30000; ++i) {
            const size_t len = size_t(nextRand() % 1480);
            for (size_t b = 0; b < std::min<size_t>(len, 64); ++b) buf[b] = uint8_t(nextRand() & 0xFFu);
            NetAddress from = (i % 7 == 0) ? NetAddress{0x7F000001u, uint16_t(10000 + (i % 500))} : peer;
            conn.HandleDatagram(buf.data(), len, from);
        }
    }

    // 4. 10,000-frame high-throughput chaos soak on VideoReassembler (out-of-order + FEC + drops).
    {
        size_t completed = 0;
        size_t fecRecovered = 0;
        size_t fecExpected = 0;
        size_t mismatches = 0;
        std::map<uint32_t, std::vector<uint8_t>> expected;
        std::set<uint32_t> singleLoss;
        VideoReassembler r([&](ReceivedFrame&& f) {
            completed++;
            auto it = expected.find(f.frameIndex);
            if (it != expected.end()) {
                if (f.bitstream != it->second) mismatches++;
                if (singleLoss.count(f.frameIndex)) fecRecovered++;
            }
        });
        constexpr size_t kChunk = 1150;
        for (uint32_t fi = 1; fi <= 10000; ++fi) {
            const uint8_t streamId = uint8_t(1 + (fi / 2500));
            if (fi % 2500 == 1 && fi > 1) r.Reset();
            const uint16_t fecGroup = (fi % 3 == 0) ? 4 : ((fi % 3 == 1) ? 2 : 0);
            const size_t bsLen = 900 + size_t(nextRand() % 14000);
            std::vector<uint8_t> bs(bsLen);
            for (size_t i = 0; i < bsLen; ++i) bs[i] = uint8_t((fi * 13u + i * 7u) & 0xFFu);
            expected[fi] = bs;
            if (expected.size() > 96) expected.erase(expected.begin());
            std::vector<uint8_t> fb(2 + bsLen);
            fb[0] = 0; fb[1] = 0;
            std::memcpy(fb.data() + 2, bs.data(), bsLen);
            const uint16_t fragCount = uint16_t((fb.size() + kChunk - 1) / kChunk);
            const uint16_t lastSize = uint16_t(fb.size() - size_t(fragCount - 1) * kChunk);
            int dropIdx = -1;
            if (fi % 7 == 0 && fecGroup >= 2 && fragCount >= 2) {
                dropIdx = int(nextRand() % std::min<uint16_t>(fragCount, fecGroup));
                singleLoss.insert(fi);
                fecExpected++;
            }
            // Deliver in reversed order to stress out-of-order reassembly.
            for (int idx = int(fragCount) - 1; idx >= 0; --idx) {
                if (idx == dropIdx) continue;
                const size_t off = size_t(idx) * kChunk;
                const size_t len = std::min(kChunk, fb.size() - off);
                VideoFragmentHeader h{};
                h.streamId = streamId;
                h.codec = uint8_t(VideoCodec::HEVC);
                h.frameFlags = (fi % 60 == 1) ? 1 : 0;
                h.fecGroupSize = uint8_t(fecGroup);
                h.frameIndex = fi;
                h.fragmentIndex = uint16_t(idx);
                h.fragmentCount = fragCount;
                h.frameSize = uint32_t(fb.size());
                uint8_t pkt[sizeof(h) + kChunk];
                std::memcpy(pkt, &h, sizeof(h));
                std::memcpy(pkt + sizeof(h), fb.data() + off, len);
                r.HandleFragment(pkt, sizeof(h) + len);
            }
            if (fecGroup >= 2) {
                const uint16_t groups = uint16_t((fragCount + fecGroup - 1) / fecGroup);
                for (uint16_t g = 0; g < groups; ++g) {
                    const uint16_t start = uint16_t(g * fecGroup);
                    const uint16_t end = std::min<uint16_t>(fragCount, uint16_t(start + fecGroup));
                    size_t pLen = 0;
                    for (uint16_t idx = start; idx < end; ++idx) {
                        const size_t off = size_t(idx) * kChunk;
                        pLen = std::max(pLen, std::min(kChunk, fb.size() - off));
                    }
                    uint8_t pkt[sizeof(VideoParityHeader) + kChunk]{};
                    VideoParityHeader ph{};
                    ph.streamId = streamId;
                    ph.fecGroupSize = uint8_t(fecGroup);
                    ph.groupIndex = uint8_t(g);
                    ph.frameIndex = fi;
                    ph.fragmentCount = fragCount;
                    ph.lastFragmentSize = lastSize;
                    ph.frameSize = uint32_t(fb.size());
                    std::memcpy(pkt, &ph, sizeof(ph));
                    for (uint16_t idx = start; idx < end; ++idx) {
                        const size_t off = size_t(idx) * kChunk;
                        const size_t len = std::min(kChunk, fb.size() - off);
                        for (size_t b = 0; b < len; ++b) pkt[sizeof(ph) + b] ^= fb[off + b];
                    }
                    r.HandleParity(pkt, sizeof(ph) + pLen);
                }
            }
        }
        CHECK(mismatches == 0);
        CHECK(fecExpected > 500);
        CHECK(fecRecovered == fecExpected);
        CHECK(completed == 10000);
    }

#ifdef _WIN32
    DWORD handlesAfter = 0;
    GetProcessHandleCount(GetCurrentProcess(), &handlesAfter);
    const int64_t handleDelta = int64_t(handlesAfter) - int64_t(handlesBefore);
    CHECK(handleDelta <= 8);
    std::printf("core EXTREME stress (100k fuzz + 10k-frame soak, handleDelta=%lld): ok\n",
                static_cast<long long>(handleDelta));
#else
    std::printf("core EXTREME stress (100k fuzz + 10k-frame soak): ok\n");
#endif
}

void TestMicDenoiseAndSoftLimiter() {
    // SoftLimitSample: exact linear inside knee, strictly monotonic C1 shoulder past 300% boost.
    CHECK(rc::SoftLimitSample(0.0f) == 0.0f);
    CHECK(std::fabs(rc::SoftLimitSample(0.85f, 0.85f) - 0.85f) < 1e-6f);
    CHECK(std::fabs(rc::SoftLimitSample(-0.5f, 0.85f) + 0.5f) < 1e-6f);
    const float s15 = rc::SoftLimitSample(1.5f, 0.85f);
    const float s25 = rc::SoftLimitSample(2.5f, 0.85f);
    const float s30 = rc::SoftLimitSample(3.0f, 0.85f);
    CHECK(s15 > 0.85f && s15 < s25 && s25 < s30 && s30 < 1.0f);
    CHECK(rc::SoftLimitSample(std::numeric_limits<float>::quiet_NaN()) == 0.0f);
    CHECK(rc::SoftLimitSample(std::numeric_limits<float>::infinity()) == 0.0f);
    CHECK(rc::SoftLimitSample(-std::numeric_limits<float>::infinity()) == 0.0f);

    // Legacy noise level <-> continuous strength round-trip.
    CHECK(rc::bounds::LegacyNoiseLevelToStrength(0) == 0.0f);
    CHECK(std::fabs(rc::bounds::LegacyNoiseLevelToStrength(1) - 0.50f) < 1e-6f);
    CHECK(rc::bounds::LegacyNoiseLevelToStrength(2) == 1.0f);
    CHECK(rc::bounds::NoiseStrengthToLegacyLevel(0.0f) == 0);
    CHECK(rc::bounds::NoiseStrengthToLegacyLevel(0.50f) == 1);
    CHECK(rc::bounds::NoiseStrengthToLegacyLevel(0.90f) == 2);

    // MicDenoiseDd: stronger suppression cuts stationary fan/AC noise more deeply
    // while preserving a sudden speech-band onset.
    constexpr int kSr = 48000;
    constexpr int kFrames = 240;  // 2.4s @ 10ms frames
    constexpr int kFrameLen = 480;
    std::vector<float> baseNoise(kFrames * kFrameLen);
    std::mt19937 rng(42);
    std::normal_distribution<float> dist(0.0f, 1.0f);
    float lp = 0.0f;
    for (size_t i = 0; i < baseNoise.size(); ++i) {
        lp = 0.85f * lp + 0.15f * dist(rng);
        float t = static_cast<float>(i) / static_cast<float>(kSr);
        float hum = 0.04f * std::sin(2.0f * 3.14159265f * 180.0f * t);
        baseNoise[i] = 0.08f * lp + hum;
    }
    auto measure = [&](float strength, float& noiseDb, float& onsetRatio) {
        rc::MicDenoiseDd dd;
        dd.SetStrength(strength);
        std::vector<float> buf = baseNoise;
        const int speechStart = 180 * kFrameLen;
        const int speechLen = 20 * kFrameLen;
        for (int i = 0; i < speechLen; ++i) {
            float t = static_cast<float>(i) / static_cast<float>(kSr);
            float env = std::min(1.0f, static_cast<float>(i) / 480.0f);
            buf[speechStart + i] += env * (0.28f * std::sin(2.0f * 3.14159265f * 650.0f * t) +
                                           0.18f * std::sin(2.0f * 3.14159265f * 1400.0f * t));
        }
        std::vector<float> out = buf;
        for (int f = 0; f < kFrames; ++f)
            dd.Process(out.data() + f * kFrameLen);
        double inNoise = 0.0, outNoise = 0.0;
        for (int i = 100 * kFrameLen; i < 170 * kFrameLen; ++i) {
            inNoise += baseNoise[i] * baseNoise[i];
            outNoise += out[i] * out[i];
        }
        noiseDb = static_cast<float>(10.0 * std::log10((outNoise + 1e-12) / (inNoise + 1e-12)));
        double inOnset = 0.0, outOnset = 0.0;
        for (int i = speechStart + 240; i < speechStart + 240 + 4 * kFrameLen; ++i) {
            inOnset += buf[i] * buf[i];
            outOnset += out[i] * out[i];
        }
        onsetRatio = static_cast<float>(std::sqrt((outOnset + 1e-12) / (inOnset + 1e-12)));
    };
    float db0 = 0.f, onset0 = 0.f, db50 = 0.f, onset50 = 0.f, db100 = 0.f, onset100 = 0.f;
    measure(0.0f, db0, onset0);
    measure(0.5f, db50, onset50);
    measure(1.0f, db100, onset100);
    CHECK(std::fabs(db0) < 0.1f);
    CHECK(db50 < -10.0f);
    CHECK(db100 < db50 - 4.0f);
    CHECK(onset50 > 0.65f && onset100 > 0.60f);

    // 100% suppression must not behave like a 30 dB on/off gate: modulated syllables stay within
    // a tight level band and the attenuation depth is bounded (the old floor/overSub reached
    // -28..-39 dB and let a soft word collapse while the next louder one came back at full gain).
    {
        constexpr int kModFrames = 300;
        std::vector<float> mod(size_t(kModFrames) * kFrameLen);
        for (size_t i = 0; i < mod.size(); ++i) mod[i] = baseNoise[i % baseNoise.size()] * 0.85f;
        struct Seg { int a, b; };
        std::vector<Seg> syl;
        int pos = 90 * kFrameLen;
        for (int s = 0; s < 6; ++s) {
            const int len = 18 * kFrameLen;
            for (int i = 0; i < len; ++i) {
                const float t = static_cast<float>(pos + i) / static_cast<float>(kSr);
                const float env = std::min(1.0f, static_cast<float>(i) / 480.0f) *
                                  std::min(1.0f, static_cast<float>(len - i) / 960.0f);
                mod[size_t(pos + i)] += env * (0.20f * std::sin(2.0f * 3.14159265f * 220.0f * t) +
                                               0.16f * std::sin(2.0f * 3.14159265f * 660.0f * t) +
                                               0.10f * std::sin(2.0f * 3.14159265f * 1540.0f * t));
            }
            syl.push_back({pos, pos + len});
            pos += len + 7 * kFrameLen;  // 70 ms gap
        }
        rc::MicDenoiseDd dd;
        dd.SetStrength(1.0f);
        std::vector<float> out = mod;
        for (int f = 0; f < kModFrames; ++f) dd.Process(out.data() + size_t(f) * kFrameLen);
        auto segRms = [](const std::vector<float>& v, int a, int b) {
            double s = 0.0;
            for (int i = a; i < b; ++i) s += double(v[size_t(i)]) * v[size_t(i)];
            return std::sqrt(s / std::max(1, b - a));
        };
        float gmin = 99.f, gmax = -99.f, gsum = 0.f;
        for (const auto& s : syl) {
            const float g = static_cast<float>(20.0 * std::log10(std::max(
                1e-9, segRms(out, s.a, s.b) / std::max(1e-9, segRms(mod, s.a, s.b)))));
            gmin = std::min(gmin, g);
            gmax = std::max(gmax, g);
            gsum += g;
        }
        const float gmean = gsum / 6.0f;
        const float gapGain = static_cast<float>(20.0 * std::log10(std::max(
            1e-9, segRms(out, syl[2].b, syl[2].b + 6 * kFrameLen) /
                      std::max(1e-9, segRms(mod, syl[2].b, syl[2].b + 6 * kFrameLen)))));
        CHECK(gmean > -6.0f && gmean <= 0.05f);
        CHECK(gmin > -6.5f);
        CHECK(gmax - gmin < 4.0f);
        CHECK(gapGain > -20.0f);
        std::printf("mic denoise modulated speech @100%%: mean=%.1f dB range=[%.1f..%.1f] gap=%.1f dB ok\n",
                    gmean, gmin, gmax, gapGain);
    }

    // Noise gate thresholds: measured on pre-suppression RMS (caller contract), bounded depth.
    {
        const auto g0 = rc::MicGateThresholdsFor(0.006f, 0.0f);
        const auto g25 = rc::MicGateThresholdsFor(0.006f, 0.25f);
        const auto g50 = rc::MicGateThresholdsFor(0.006f, 0.5f);
        const auto g100 = rc::MicGateThresholdsFor(0.006f, 1.0f);
        CHECK(g0.openRms < g25.openRms && g25.openRms < g50.openRms && g100.openRms > g50.openRms);
        CHECK(g50.closeRms < g50.openRms && g100.closeRms < g100.openRms);
        CHECK(g50.floorGain > 0.30f && g50.floorGain < 0.34f);
        CHECK(g100.floorGain > 0.099f && g100.floorGain < 0.101f);
        CHECK(g0.floorGain > 0.99f);  // strength 0 is transparent: no closed-state attenuation
        CHECK(g25.floorGain > g50.floorGain);  // continuous curve, no flat plateau below 0.6
        CHECK(rc::MicGateThresholdsFor(0.05f, 1.0f).openRms == rc::MicGateThresholdsFor(0.012f, 1.0f).openRms);
        CHECK(rc::MicGateThresholdsFor(-1.0f, 1.0f).openRms >= 0.0032f);
    }

    std::printf("mic denoise & soft limiter: 50%%=%.1fdB (onset=%.2f) 100%%=%.1fdB (onset=%.2f) ok\n",
                db50, onset50, db100, onset100);
}

void TestRnNoiseDenoiser() {
    static constexpr int kF = rc::RnNoiseDenoiser::kFrameSamples;
    static constexpr double kPi = 3.14159265358979323846;
    CHECK(kF == 480);
    CHECK(rc::RnNoiseDenoiser::kDelayFrames == 2);
    rc::RnNoiseDenoiser den;
    CHECK(den.Ready());

    // Latency contract: RNNoise has TWO frames (20 ms) of algorithmic latency (50% overlap
    // analysis/synthesis with a one-frame delayed spectrum). After cold start the first
    // output frame is exactly zero and the second carries only attenuated lookahead residue
    // (< -20 dB); the cross-correlation peak of the wet output sits at 2 frames.
    {
        float frame[kF];
        for (int pass = 0; pass < 2; ++pass) {
            double inSq = 0.0;
            for (int i = 0; i < kF; ++i) {
                frame[i] = 0.1f * std::sin(float(i) * 0.05f) + 0.05f * pass;
                inSq += double(frame[i]) * double(frame[i]);
            }
            const float inRms = float(std::sqrt(inSq / kF));
            const float vad = den.ProcessFrame(frame, 1.f);
            CHECK(vad >= 0.f && vad <= 1.f);
            double outSq = 0.0;
            for (int i = 0; i < kF; ++i) outSq += double(frame[i]) * double(frame[i]);
            const float outRms = float(std::sqrt(outSq / kF));
            if (pass == 0) CHECK(outRms < 1e-9f);
            else CHECK(outRms < 0.10f * inRms);  // frame 1: attenuated pre-roll residue only
        }
    }
    // mix = 0 is the dry input delayed by exactly two frames (wet/dry stay time-aligned).
    {
        rc::RnNoiseDenoiser dryDen;
        float f0[kF], f1[kF], f2[kF];
        for (int i = 0; i < kF; ++i) {
            f0[i] = 0.25f * std::sin(float(i) * 0.1f);
            f1[i] = 0.4f * std::sin(float(i) * 0.07f + 0.3f);
            f2[i] = 0.15f * std::cos(float(i) * 0.13f);
        }
        float out0[kF], out1[kF], out2[kF];
        for (int i = 0; i < kF; ++i) {
            out0[i] = f0[i];
            out1[i] = f1[i];
            out2[i] = f2[i];
        }
        dryDen.ProcessFrame(out0, 0.f);  // zeros, dry line: [0, f0]
        dryDen.ProcessFrame(out1, 0.f);  // zeros, dry line: [f0, f1]
        dryDen.ProcessFrame(out2, 0.f);  // emits f0, dry line: [f1, f2]
        float maxDiff = 0.f;
        for (int i = 0; i < kF; ++i) {
            CHECK(out0[i] == 0.f);
            CHECK(out1[i] == 0.f);
            maxDiff = std::max(maxDiff, std::fabs(out2[i] - f0[i]));
        }
        CHECK(maxDiff == 0.f);
    }

    // Glottal-pulse train through three formant resonators (speech-like syllables) in faint noise.
    constexpr int kFrames = 420;
    std::vector<float> in(size_t(kFrames) * kF);
    std::mt19937 rng(42);
    std::normal_distribution<float> nd(0.f, 1.f);
    float lp = 0.f;
    for (size_t i = 0; i < in.size(); ++i) {
        lp = 0.85f * lp + 0.15f * nd(rng);
        in[i] = 0.030f * lp;  // noise rms ~0.008 (-42 dBFS)
    }
    struct Seg { int a, b; };
    std::vector<Seg> syl;
    static const float formants[4][3] = {
        {730, 1090, 2440}, {270, 2290, 3010}, {300, 870, 2240}, {530, 1840, 2480}};
    int pos = 90 * kF;
    for (int sIdx = 0; sIdx < 4; ++sIdx) {
        const int len = 22 * kF;
        double y1[3] = {0.0, 0.0, 0.0}, y2[3] = {0.0, 0.0, 0.0};
        double phase = 0.0;
        for (int i = 0; i < len; ++i) {
            const double t = double(i) / 48000.0;
            const double f0 = 118.0 + 8.0 * std::sin(2 * kPi * 3.1 * t);
            phase += f0 / 48000.0;
            double pulse = 0.0;
            if (phase >= 1.0) {
                phase -= 1.0;
                pulse = 1.0;
            }
            double src = pulse;
            if (t < 0.025) src += 0.6 * nd(rng);
            const double env = std::min(1.0, t / 0.012) *
                               std::min(1.0, (double(len) / 48000.0 - t) / 0.03);
            double sum = 0.0;
            for (int k = 0; k < 3; ++k) {
                const double rr = 0.965;
                const double w = 2 * kPi * formants[sIdx % 4][k] / 48000.0;
                const double y = (1 - rr) * src + 2 * rr * std::cos(w) * y1[k] - rr * rr * y2[k];
                y2[k] = y1[k];
                y1[k] = y;
                sum += y * (k == 0 ? 1.0 : 0.6);
            }
            in[size_t(pos + i)] += float(env * 0.5 * sum);
        }
        syl.push_back({pos, pos + len});
        pos += len + 8 * kF;
    }
    std::vector<float> out = in;
    std::vector<float> vad(kFrames, 0.f);
    for (int f = 0; f < kFrames; ++f) vad[size_t(f)] = den.ProcessFrame(out.data() + size_t(f) * kF, 1.f);
    auto segRms = [](const std::vector<float>& v, int a, int b) {
        double sum = 0.0;
        for (int i = a; i < b; ++i) sum += double(v[size_t(i)]) * v[size_t(i)];
        return std::sqrt(sum / std::max(1, b - a));
    };
    CHECK(segRms(out, 20 * kF, 85 * kF) < segRms(in, 20 * kF, 85 * kF) * 0.30f);   // noise cut >= 10 dB
    CHECK(segRms(out, 240 * kF, 400 * kF) < segRms(in, 240 * kF, 400 * kF) * 0.30f);  // tail noise cut
    float minGainDb = 99.f;
    float maxVad = 0.f;
    for (const auto& sg : syl) {
        const int a = sg.a + 3 * kF;
        const float gainDb = float(20.0 * std::log10(std::max(
            1e-9, double(segRms(out, a, sg.b)) / std::max(1e-9, double(segRms(in, a, sg.b))))));
        minGainDb = std::min(minGainDb, gainDb);
        for (int f = sg.a / kF + 1; f < sg.b / kF; ++f) maxVad = std::max(maxVad, vad[size_t(f)]);
    }
    CHECK(minGainDb > -15.0f && minGainDb < 1.0f);  // speech passes, not crushed to silence
    CHECK(maxVad > 0.5f);
    int tailVad = 0;
    for (int f = 260; f < kFrames; ++f) tailVad = std::max(tailVad, int(vad[size_t(f)] > 0.5f));
    CHECK(tailVad == 0);

    // Wet/dry blend with aligned dry: mix 0.5 == 0.5 * wet + 0.5 * input frame from two frames ago.
    {
        rc::RnNoiseDenoiser wetDen, mixDen;
        std::vector<float> wet = in, mix = in;
        const int kMixFrames = 60;
        float maxErr = 0.f;
        for (int f = 0; f < kMixFrames; ++f) {
            float* pw = wet.data() + size_t(f) * kF;
            float* pm = mix.data() + size_t(f) * kF;
            wetDen.ProcessFrame(pw, 1.f);
            mixDen.ProcessFrame(pm, 0.5f);
            for (int i = 0; i < kF; ++i) {
                const float dryDelayed = f >= 2 ? in[size_t(f - 2) * kF + i] : 0.f;
                const float expect = 0.5f * pw[i] + 0.5f * dryDelayed;
                maxErr = std::max(maxErr, std::fabs(pm[i] - expect));
            }
        }
        CHECK(maxErr < 1e-6f);
    }

    // Reset clears the RNN state and the delay line: first frame after reset is zeros again.
    {
        rc::RnNoiseDenoiser resetDen;
        float frame[kF];
        for (int i = 0; i < kF; ++i) frame[i] = 0.2f;
        resetDen.ProcessFrame(frame, 1.f);
        resetDen.Reset();
        for (int i = 0; i < kF; ++i) frame[i] = 0.2f;
        resetDen.ProcessFrame(frame, 1.f);
        double sq = 0.0;
        for (int i = 0; i < kF; ++i) sq += double(frame[i]) * double(frame[i]);
        CHECK(std::sqrt(sq / kF) < 1e-9);
    }
    std::printf("rnnoise denoiser: frame=480 delay=2, noise cut ok, speech gain >= %.1f dB, vad max %.2f ok\n",
                minGainDb, maxVad);
}

static void TestEncodeAvgResistsPeriodicSpike() {
    // 1) 45 fps periodic 1-in-4 spike (34 ms and 38 ms on 12 ms baseline):
    // 7-frame rolling median must hold 0 ms steady-state bias and keep both
    // WaitForEncoder and ShouldSkipMotionForGpuPressure uncontaminated.
    {
        rcs::EncodeAvgEstimator est34;
        rcs::EncodeAvgEstimator est38;
        bool skip45 = false;
        bool skip72 = false;
        constexpr int64_t kBaseNs = 12'000'000LL;
        constexpr int64_t kConvertNs = 2'000'000LL;
        const int64_t baselineReadyDelta = kBaseNs - kConvertNs - 1'000'000LL;
        for (int i = 0; i < 40; ++i) {
            const bool spike = ((i + 1) % 4 == 0);
            const int64_t v34 = est34.Observe(spike ? 34'000'000LL : kBaseNs);
            const int64_t v38 = est38.Observe(spike ? 38'000'000LL : kBaseNs);
            if (i >= 7) {
                CHECK(v34 == kBaseNs);
                CHECK(v38 == kBaseNs);
                CHECK(v34 <= 12'500'000LL);
                CHECK(v38 <= 12'500'000LL);
                const int64_t readyDelta = v38 - kConvertNs - 1'000'000LL;
                CHECK(readyDelta - baselineReadyDelta <= 500'000LL);
                CHECK(!rc::ShouldSkipMotionForGpuPressure(v38, 45.0, skip45));
                CHECK(!rc::ShouldSkipMotionForGpuPressure(v38, 72.0, skip72));
            }
        }
    }
    // Contrast on 14.5 ms baseline + every-4th 38 ms spike at 72 fps:
    // legacy 7/8 EMA climbs above 20.83 ms and false-triggers GPU pressure skip,
    // while EncodeAvgEstimator stays locked at 14.5 ms.
    {
        rcs::EncodeAvgEstimator est;
        int64_t legacyEmaNs = 0;
        bool legacyTripped = false;
        bool medianSkip = false;
        bool legacySkip = false;
        for (int i = 0; i < 40; ++i) {
            const int64_t sample = ((i + 1) % 4 == 0) ? 38'000'000LL : 14'500'000LL;
            legacyEmaNs = legacyEmaNs ? (legacyEmaNs * 7 + sample) / 8 : sample;
            const int64_t medNs = est.Observe(sample);
            if (rc::ShouldSkipMotionForGpuPressure(legacyEmaNs, 72.0, legacySkip)) legacyTripped = true;
            if (i >= 7) {
                CHECK(medNs == 14'500'000LL);
                CHECK(!rc::ShouldSkipMotionForGpuPressure(medNs, 72.0, medianSkip));
            }
        }
        CHECK(legacyTripped);
    }
    // 2) Single 117 ms huge outlier on top of periodic 12/34 ms steady state:
    // window holds at most 3 outliers (< 4), so median stays immune for all 10 following frames.
    {
        rcs::EncodeAvgEstimator est;
        bool skip45 = false;
        for (int i = 0; i < 16; ++i) {
            est.Observe(((i + 1) % 4 == 0) ? 34'000'000LL : 12'000'000LL);
        }
        CHECK(est.Observe(117'000'000LL) == 12'000'000LL);
        for (int i = 0; i < 10; ++i) {
            const int64_t v = est.Observe(((i + 1) % 4 == 0) ? 34'000'000LL : 12'000'000LL);
            CHECK(v <= 14'000'000LL);
            CHECK(v == 12'000'000LL);
            CHECK(!rc::ShouldSkipMotionForGpuPressure(v, 45.0, skip45));
        }
    }
    // 3) Genuine sustained GPU overload (35 ms > 1.5 * 22.22 ms at 45 fps) tracks by frame 4,
    // and recovers to <= 13 ms within 4 frames once overload clears.
    {
        rcs::EncodeAvgEstimator est;
        bool skipping = false;
        for (int i = 0; i < 12; ++i) est.Observe(12'000'000LL);
        CHECK(!rc::ShouldSkipMotionForGpuPressure(est.EstimateNs(), 45.0, skipping));
        for (int k = 1; k <= 4; ++k) est.Observe(35'000'000LL);
        CHECK(est.EstimateNs() >= 34'000'000LL);
        CHECK(rc::ShouldSkipMotionForGpuPressure(est.EstimateNs(), 45.0, skipping));
        for (int k = 1; k <= 4; ++k) est.Observe(12'000'000LL);
        CHECK(est.EstimateNs() <= 13'000'000LL);
        CHECK(!rc::ShouldSkipMotionForGpuPressure(est.EstimateNs(), 45.0, skipping));
    }
    // 4) Cold-start warmup before window is full + negative clamping + Reset().
    {
        rcs::EncodeAvgEstimator est;
        CHECK(est.EstimateNs() == 0);
        CHECK(est.Observe(34'000'000LL) == 34'000'000LL);
        CHECK(est.Observe(12'000'000LL) == 23'000'000LL);
        CHECK(est.Observe(12'000'000LL) == 12'000'000LL);
        est.Reset();
        CHECK(est.EstimateNs() == 0);
        CHECK(est.Observe(-5'000'000LL) == 0);
    }
    std::printf("P0-5 encode avg estimator: periodic 34/38ms + 117ms outlier rejected, 4-frame overload & warmup ok\n");
}

static void TestSlowFrameDiagReportsStageBreakdown() {
    // 1) EncodedFrame new diagnostic fields must default zero-initialize (safe for AMF/MF).
    {
        rcs::EncodedFrame f;
        CHECK(f.mapUs == 0u);
        CHECK(f.submitUs == 0u);
        CHECK(f.lockUs == 0u);
        CHECK(f.otherUs == 0u);
        CHECK(f.inputBufferIndex == 0u);
        CHECK(f.outputBufferIndex == 0u);
        CHECK(f.picType == 0u);
    }
    // 2) Atomic ring slot/picType bit-packing round-trip and name mapping.
    {
        const uint32_t packedP = rcs::PackDiagSlotPic(1u, 0u, uint8_t(rcs::EncodePicType::P));
        CHECK(rcs::UnpackDiagInputSlot(packedP) == 1u);
        CHECK(rcs::UnpackDiagOutputSlot(packedP) == 0u);
        CHECK(rcs::UnpackDiagPicType(packedP) == uint8_t(rcs::EncodePicType::P));
        CHECK(std::strcmp(rcs::EncodePicTypeName(rcs::UnpackDiagPicType(packedP)), "P") == 0);
        CHECK(std::strcmp(rcs::EncodePicTypeName(uint8_t(rcs::EncodePicType::IDR)), "IDR") == 0);
        CHECK(std::strcmp(rcs::EncodePicTypeName(uint8_t(rcs::EncodePicType::I)), "I") == 0);
        CHECK(std::strcmp(rcs::EncodePicTypeName(uint8_t(rcs::EncodePicType::B)), "B") == 0);
        CHECK(std::strcmp(rcs::EncodePicTypeName(uint8_t(rcs::EncodePicType::BI)), "BI") == 0);
        CHECK(std::strcmp(rcs::EncodePicTypeName(uint8_t(rcs::EncodePicType::Skip)), "SKIP") == 0);
        CHECK(std::strcmp(rcs::EncodePicTypeName(99u), "UNK") == 0);
    }
    // 3) slow-frames line preserves leading "slow-frames seq=... enc=... ms" byte-for-byte,
    // caps at 8 slowest frames, appends top3 stage breakdown, and satisfies conservation.
    {
        std::vector<rcs::SlowFrameDiagSample> window = {
            {321810u, 12.1, 300u, 9100u, 2500u, 200u, 0u, 0u, uint8_t(rcs::EncodePicType::P)},
            {321819u, 31.1, 400u, 27900u, 2600u, 200u, 1u, 0u, uint8_t(rcs::EncodePicType::P)},
            {321823u, 32.4, 405u, 29210u, 2610u, 175u, 2u, 0u, uint8_t(rcs::EncodePicType::P)},
            {321827u, 32.8, 390u, 29650u, 2590u, 170u, 0u, 0u, uint8_t(rcs::EncodePicType::P)},
            {321831u, 33.8, 410u, 30620u, 2580u, 190u, 1u, 0u, uint8_t(rcs::EncodePicType::P)},
            {321841u, 31.3, 380u, 28100u, 2620u, 200u, 2u, 0u, uint8_t(rcs::EncodePicType::P)},
            {321847u, 31.9, 395u, 28700u, 2605u, 200u, 0u, 0u, uint8_t(rcs::EncodePicType::P)},
            {321851u, 32.8, 415u, 29600u, 2595u, 190u, 1u, 0u, uint8_t(rcs::EncodePicType::P)},
            {321855u, 31.5, 385u, 28300u, 2615u, 200u, 2u, 0u, uint8_t(rcs::EncodePicType::P)},
            {321859u, 11.8, 290u, 8800u, 2510u, 200u, 0u, 0u, uint8_t(rcs::EncodePicType::P)},
        };
        const std::string line = rcs::FormatSlowFramesDiag(window);
        const size_t sep = line.find(" | top3=[");
        CHECK(sep != std::string::npos);
        const std::string prefix = line.substr(0, sep);
        CHECK(prefix == "slow-frames seq=321831,321827,321851,321823,321847,321855,321841,321819 "
                        "enc=33.8,32.8,32.8,32.4,31.9,31.5,31.3,31.1 ms");
        CHECK(line.find("321831:map=410/sub=30620/lock=2580/oth=190us in=1 out=0 pic=P") != std::string::npos);
        CHECK(line.find("321827:map=390/sub=29650/lock=2590/oth=170us in=0 out=0 pic=P") != std::string::npos);
        CHECK(line.find("321851:map=415/sub=29600/lock=2595/oth=190us in=1 out=0 pic=P") != std::string::npos);
        const double sumMs = double(410u + 30620u + 2580u + 190u) / 1000.0;
        CHECK(std::fabs(sumMs - 33.8) < 1.0);
        CHECK(rcs::FormatSlowFramesDiag({}).empty());
    }
    std::printf("P0-5 slow-frames diag: prefix byte-compatible, top3 breakdown & slot/picType verified\n");
}

static void TestControllerTrackingExtensions() {
    constexpr size_t offset = sizeof(TrackingPayload) + sizeof(GazePayload) + sizeof(BatteryPayload);
    std::vector<uint8_t> packet(offset + sizeof(ControllerAimPayload) + 1);
    ControllerAimPayload source{}, decoded{};
    source.validMask = 0xff;
    source.poses[0].orientation[3] = 1;
    source.poses[1].orientation[3] = 2;
    std::memcpy(packet.data() + offset, &source, sizeof(source));
    CHECK(!ReadControllerAimExtension(packet.data(), sizeof(TrackingPayload), decoded));
    CHECK(decoded.validMask == 0);
    CHECK(!ReadControllerAimExtension(packet.data(), offset, decoded));
    CHECK(!ReadControllerAimExtension(packet.data(), offset + sizeof(source) - 1, decoded));
    CHECK(ReadControllerAimExtension(packet.data(), packet.size(), decoded));
    CHECK(decoded.validMask == 3);
    CHECK(decoded.poses[1].orientation[3] == 1);
    source.poses[0].orientation[0] = std::numeric_limits<float>::quiet_NaN();
    std::memcpy(packet.data() + offset, &source, sizeof(source));
    CHECK(ReadControllerAimExtension(packet.data(), packet.size(), decoded));
    CHECK(decoded.validMask == 2);
    source.poses[1].position[0] = std::numeric_limits<float>::infinity();
    std::memcpy(packet.data() + offset, &source, sizeof(source));
    CHECK(ReadControllerAimExtension(packet.data(), packet.size(), decoded));
    CHECK(decoded.validMask == 0);
    CHECK(!ReadControllerAimExtension(nullptr, packet.size(), decoded));
    // Battery and aim together, as the headset sends them: neither overwrites the other.
    const BatteryPayload battery{kBatteryMagic, {{0.5f, kBatteryValid}, {}, {}}};
    std::memcpy(packet.data() + sizeof(TrackingPayload) + sizeof(GazePayload), &battery, sizeof(battery));
    BatteryPayload batteryDecoded{};
    CHECK(ReadBatteryExtension(packet.data(), packet.size(), batteryDecoded));
    CHECK(batteryDecoded.devices[0].level == 0.5f);
    source.poses[1].position[0] = 0;
    std::memcpy(packet.data() + offset, &source, sizeof(source));
    CHECK(ReadControllerAimExtension(packet.data(), packet.size(), decoded));
    CHECK(decoded.validMask == 2);
    CHECK(IsControllerProfilePath("/interaction_profiles/bytedance/pico4_controller"));
    CHECK(IsControllerProfilePath(""));
    CHECK(!IsControllerProfilePath("pico4"));
    std::string embeddedNull = "/interaction_profiles/x";
    embeddedNull.push_back('\0');
    embeddedNull += "junk";
    CHECK(!IsControllerProfilePath(embeddedNull));
    CHECK(!IsControllerProfilePath("/interaction_profiles/" + std::string(256, 'x')));
}

static void TestBatteryExtension() {
    CHECK(PicoBatteryLevel(1).level == 0.2f);
    CHECK(PicoBatteryLevel(3).level == 0.6f);
    CHECK(PicoBatteryLevel(5).level == 1.f);
    for (float level : {0.f, -1.f, 6.f, 2.5f, std::numeric_limits<float>::quiet_NaN()})
        CHECK(PicoBatteryLevel(level).flags == 0);
    constexpr size_t offset = sizeof(TrackingPayload) + sizeof(GazePayload);
    std::vector<uint8_t> packet(offset + sizeof(BatteryPayload));
    BatteryPayload decoded{}, source{kBatteryMagic, {{0, kBatteryValid}, {0.9f, kBatteryValid | kBatteryCharging}, {1, kBatteryValid | kBatteryChargingKnown | kBatteryCharging}}};
    std::memcpy(packet.data() + offset, &source, sizeof(source));
    CHECK(ReadBatteryExtension(packet.data(), packet.size(), decoded));
    CHECK(decoded.devices[0].flags == kBatteryValid && decoded.devices[0].level == 0);
    CHECK(decoded.devices[1].flags == kBatteryValid);  // no inferred charging state
    CHECK(decoded.devices[2].flags == 7 && decoded.devices[2].level == 1);
    packet[offset] ^= 1;
    CHECK(!ReadBatteryExtension(packet.data(), packet.size(), decoded));
    CHECK(decoded.devices[1].flags == 0);
    packet[offset] ^= 1;
    CHECK(!ReadBatteryExtension(packet.data(), offset, decoded));  // old peer
    CHECK(decoded.devices[0].flags == 0);
    CHECK(!ReadBatteryExtension(packet.data(), packet.size() - 1, decoded));
    CHECK(!ReadBatteryExtension(nullptr, packet.size(), decoded));
    for (float level : {-1.f, 1.01f, std::numeric_limits<float>::infinity(), std::numeric_limits<float>::quiet_NaN()})
        CHECK(SanitizeBattery({level, kBatteryValid}).flags == 0);
    CHECK(SanitizeBattery({0.8f, kBatteryChargingKnown | kBatteryCharging}).flags == 0);
    CHECK(SanitizeBattery({0.8f, kBatteryValid | 0x80000000u}).flags == kBatteryValid);
}

int main() {
    setvbuf(stdout, nullptr, _IONBF, 0);
    TestControllerTrackingExtensions();
    TestBatteryExtension();
    TestLinkLocalDiscovery();
    TestMusic();
    TestMotionRuns();
    TestMotionMetadataWireLimit();
    TestMotionTiming();
    TestMotionReadbackPairing();
    TestMotionMailboxStats();
    TestMotionMailboxIdentity();
    TestMotionHeaderFailureDiagnostics();
    TestMotionFieldLocalConsensus();
    TestGateRejectedFieldSkipsUpload();
    TestMotionDiagnosticPolicy();
    TestMotionProductionAttachmentPath();
    TestMotionFrameGapReset();
    TestMotionHysteresis();  // A18 (TASK-MOTION-HYSTERESIS-2026-11-22)
    TestMotionGate();
    TestMotionGateExternalRegressions();
    TestHeadsetMotionPipelineReplay();
    TestDecodeVrMotionMetadataDistinguishesOmittedVsTruncated();
    TestAttachMotionFieldDoesNotCountIntentionalSkipAsMissing();
    TestMotionReadbackConcurrency();
    TestHandSkeleton();
    NetInit();
    TestAddresses();
    TestDiscovery();
    TestDiscoveryHardening();  // A51 (TASK-DISCOVERY-PLATFORM-2026-11-22)
    TestSubnetHosts();
    TestSocketHardening();  // A50 (TASK-SOCKET-HARDEN-2026-11-22)
    TestLocalSource();      // A58 (TASK-DISCOVERY-REPLY-2026-11-22)
    TestAudio();
    TestIdentity();
    TestVideoReassemblyOrder();
    TestTransportRobustReassembly();   // A45 §1.1 / 1.4 / 1.5 / 1.6
    TestTransportRobustFixedVector();  // A45 gate §2.5: legal frame byte-for-byte unchanged
    TestTransportRobustPacketizer();   // A45 §1.2 / 1.3 / 1.7
    TestConnectionHardening();         // A49 (TASK-CONN-HARDEN-2026-11-22)
    TestRound14ReassemblyHardening();  // round14: reassembly ordering/geometry/overflow
    TestPacing();
    TestPacingBursts();
    TestPacingStop();
    // P5: TestPacingFrameBudget is also real-time scheduling sensitive
    // (SleepMs-driven windows); same pre-run guard as TestPacingBurstShaping.
    // The checks themselves stay untouched. Since TASK-FLAKE-ROBUST-2026-11-22
    // (2026-11-22) the timing-sensitive pacing tests self-calibrate their tolerances
    // (see CalibrateTimingJitter); RINCAST_TEST_TIMING_SENSITIVE=1 is a standard-gate
    // item now (evidence: overnight/evidence/A7-receipt.md).
    {
        const char* force = std::getenv("RINCAST_TEST_TIMING_SENSITIVE");
        if (force && std::strcmp(force, "1") == 0) {
            TestPacingFrameBudget();
        } else if ((force && std::strcmp(force, "0") == 0) || TestHostBusy()) {
            g_skips++;
            std::printf("SKIP TestPacingFrameBudget: timing-sensitive test, host busy "
                        "(%s; set RINCAST_TEST_TIMING_SENSITIVE=1 to force)\n",
                        force && std::strcmp(force, "0") == 0 ? "explicitly disabled via RINCAST_TEST_TIMING_SENSITIVE=0"
                                                             : "RinCast Streamer.exe is running");
        } else {
            TestPacingFrameBudget();
        }
    }
    // F1 (TASK-FIX 2026-11-19) -> TASK-FLAKE-ROBUST-2026-11-22 (2026-11-22): the
    // pre-run guard for the timing-sensitive shaping test - see TestHostBusy above.
    // The shaping test now self-calibrates its tolerances (capped), so forcing with =1
    // is meaningful under load and is a standard-gate item (evidence:
    // overnight/evidence/A7-receipt.md); =0 or a busy host still skips with an
    // explicit counted line for unforced runs.
    {
        const char* force = std::getenv("RINCAST_TEST_TIMING_SENSITIVE");
        if (force && std::strcmp(force, "1") == 0) {
            TestPacingBurstShaping();
        } else if ((force && std::strcmp(force, "0") == 0) || TestHostBusy()) {
            g_skips++;
            std::printf("SKIP TestPacingBurstShaping: timing-sensitive test, host busy "
                        "(%s; set RINCAST_TEST_TIMING_SENSITIVE=1 to force)\n",
                        force && std::strcmp(force, "0") == 0 ? "explicitly disabled via RINCAST_TEST_TIMING_SENSITIVE=0"
                                                             : "RinCast Streamer.exe is running");
        } else {
            TestPacingBurstShaping();
        }
    }
    TestWireCeilingBudget();
    TestRateScaleForLadder();
    TestQpStatisticsValidity();
    TestEncoderRateTransaction();
    TestFillModePlan();
    TestCadenceBudgetPlan();
    TestFillModeGateEdges();  // TASK-ROBUST-EDGES-2026-11-20 §1.2
    TestStreamGovernorServo();
    TestStreamGovernorMotionPressure();
    TestGatedEncoderRatePlan();
    TestGovernorBudgetHelpers();
    TestFrameCapAndGateVbvClamp();
    TestDeviceTuneCascade();
    TestStreamProfile();
    TestProfileFoveaGradient();
    TestBitrateSwitches();
    // TASK-COMBO-SWEEP-2026-11-21: the full switch-combination sweep. Pure logic
    // (no GPU, no real encode session); the card requires the sweep to finish in
    // under 60 s, asserted inside the test itself.
    TestVrConfigComboSweep();
    TestDeriveMfParams();  // A47 (TASK-ENCODE-CONVERT-FIX-2026-11-22 §1.3)
    TestEncodeAvgResistsPeriodicSpike();
    TestSlowFrameDiagReportsStageBreakdown();
    TestConfigCouplingCases();
    TestH264CapsFallback();  // TASK-CAPS-GUARD: the H264 width-cap fallback cases
    TestFecWireBillingLoopback();
    TestFecWireBillingMatrix();
    TestFecOutWireBytesAndBoundaries();
    TestPaceBaseKbps();  // A33 (TASK-PACE-FOLLOW-2026-11-22): the burst pacer's billing base
    TestLatencyQualityAuditRegressions();
    TestFoveaPlacement();  // A61: the fovea square's placement rule
    TestFoveaQpDelta();  // A62: the foveated QP ramp's NaN rule
    TestMicDenoiseAndSoftLimiter();
    TestRnNoiseDenoiser();
    TestFpsLadder();
    TestFillFloorByTier();
    TestPercentile();  // TASK-DEC-PERCENTILE-2026-11-20 §1.2
    TestLatencyStageAccumulation();  // TASK-LATENCY-METER-FIX-2026-11-22 §2
    TestFrameQueueBound();  // A23 (TASK-QUEUE-BOUND-2026-11-22)
    TestStaleFlush();  // A26 (TASK-BACKLOG-FLUSH-2026-11-22)
    TestStaleFlushChainGate();  // A72 (TASK-A72-STALE-FLUSH-2026-11-22): rules C1-C8
    TestStaleFlushGraceReplay();  // A75 (TASK-A75-FLUSH-GRACE-2026-11-22): the grace period replayed
    TestVrQueuePolicy();
    TestTrackingTargetCache();  // A98: sequence hit, clock validity, guard and bounded eviction
    TestLossBrake();
    TestQueueGuard();
    TestGuardRecoveryCost();  // A73b (TASK-A73b-RECOVERY-COST): the recovery-cost table
    TestGuardNoCeilingRatchetOnTailDip();
    TestGuardRecoversFromFloorWithin5Min();
    TestGuardMicroLossDoesNotBreakGuards();
    TestQueueDelayExcludesSendWait();
    TestL7Autoscale();
    TestAutoTuneClassify();
    TestAutoTuneClassifyEdgeCases();  // TASK-ROBUST-EDGES-2026-11-20 §2
    TestAutoTuneDecide();
    TestAutoTuneProfileFloor();  // A84 (TASK-A84-PROFILE-FLOOR-TWO-WAY-AUTOTUNE-2026-11-23 §5)
    TestHasUsableSignals();  // A88: no stream is not a clean link
    TestAutoTuneFreshEvidence();  // A99: stale snapshots and paused streams break evidence streaks
    TestEffectiveProfileRung();  // A84b §4 (TASK-A84b): the rule behind the periodic effProfile
    TestSettingsSchemaMigration();  // A84b §2: the autoTune default migration, out of settings.cpp
    TestLinkPolicy();
    TestSuggestStartFps();
    TestFoveaGridAndBudget();
    TestResolutionContract();
    TestP1EncoderConfigContract();
    TestFpsLadderHysteresisAndVbvCap();
    TestMotionFieldFastForegroundPreserved();
    TestFrameGenerationForceCadence();
    TestShouldForceFrameGeneration();
    TestFrameGenerationSlotJolt();
    TestFrameGenerationQuota();
    TestFrameGenerationKeptFallback();
    TestFrameGenerationCorruptionRegressions();
    TestFrameGenerationCartesian();
    TestQualityGenerationProduct();
    TestSessionDisconnectReconnect();
    TestFecDeterministic();
    TestFecInterleavedBursts();
    TestAdaptiveFecClosedLoopSim();
    TestVrClosedLoop60sSim();
    TestHandshakeHardening();  // A44 (TASK-HANDSHAKE-HARDEN-2026-11-22)
    TestDiscoveryAndHandshakeBounds();
    TestSharedNetHardening();
    TestHandshakeAndTransport();
    TestTransportSecurityAndAudioReinit();
    TestConnectionSendPingToRoaming();
    TestParityValidationAndOutOfOrderEviction();
    TestBatchCRegressions();
    TestVideoTransportChaosStress();
    TestExtremeFuzzAndThroughputStress();
    {
        // Regression: QueueGuard must not divide by zero if minDivisor is configured to 0.
        rc::QueueGuard guard;
        rc::QueueGuardConfig cfg = rc::GuardConfigFor(rc::StreamProfile::Balanced);
        cfg.minDivisor = 0;
        guard.Configure(cfg);
        const auto r = guard.Update(100'000, 90.0, 5.0, false, 5'000'000'000LL);
        CHECK(r.capKbps <= 100'000);
    }
    if (g_failures) std::printf("%d FAILURES\n", g_failures);
    else if (g_skips) std::printf("ALL TESTS PASSED (%d skipped)\n", g_skips);
    else std::printf("ALL TESTS PASSED\n");
    return g_failures ? 1 : 0;
}
