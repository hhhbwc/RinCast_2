// Headset networking: LAN discovery and the stream connection to a PC.
#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <functional>
#include <utility>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "nlohmann/json.hpp"
#include "rc/connection.h"
#include "rc/crypto.h"
#include "rc/socket.h"
#include "rc/video_transport.h"

namespace rv {

using json = nlohmann::json;

// Reads a string field from a JSON object without throwing on null, non-object, or wrong-typed values.
// Prevents malformed Reject/Welcome/Rendezvous packets from terminating the StreamClient network thread.
// Called by StreamClient in stream_client.cpp and unit-tested by rincast-headset-tests.
inline std::string JsonStrField(const json& obj, const char* key, const std::string& fallback = {}) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    return (it != obj.end() && it->is_string()) ? it->get<std::string>() : fallback;
}

// Validates a rendezvous "registered" JSON message and extracts string peer endpoints without throwing.
// Prevents malformed rendezvous datagrams from aborting StreamClient::HandleRendezvous via json::type_error.
// Called by StreamClient::HandleRendezvous() in stream_client.cpp and unit-tested by rincast-headset-tests.
inline bool ParseRendezvousPeers(const json& j, const std::string& expectedSession, std::vector<std::string>& outPeers) {
    outPeers.clear();
    if (!j.is_object()) return false;
    if (JsonStrField(j, "op") != "registered" || JsonStrField(j, "session") != expectedSession) return false;
    if (const auto it = j.find("peers"); it != j.end() && it->is_array()) {
        for (const auto& p : *it) {
            if (p.is_string()) outPeers.push_back(p.get<std::string>());
        }
    }
    if (const auto it = j.find("peer"); it != j.end() && it->is_string()) {
        outPeers.push_back(it->get<std::string>());
    }
    return true;
}

// Computes a neighbor UDP port offset while rejecting wraparound to port 0 or > 65535.
// Prevents port-prediction probes from sending to invalid port 0 or wrapped low ports.
// Called by SendWithPortGuesses() in stream_client.cpp and unit-tested by rincast-headset-tests.
inline bool GuessNeighborPort(uint16_t basePort, int delta, uint16_t& outPort) {
    const int cand = int(basePort) + delta;
    if (cand <= 0 || cand > 65535) return false;
    outPort = uint16_t(cand);
    return true;
}

// Converts a decode duration in milliseconds to bounded microseconds, rejecting non-finite or negative values.
// Prevents undefined float-to-uint32 conversion in FeedDecodeSample() on corrupt timing samples.
// Called by StreamClient::FeedDecodeSample() in stream_client.cpp and unit-tested by rincast-headset-tests.
inline bool SanitizeDecodeSampleUs(double decodeMs, uint32_t& outUs) {
    if (!std::isfinite(decodeMs) || decodeMs < 0.0) return false;
    const double clamped = std::min(decodeMs, 10000.0);
    outUs = uint32_t(clamped * 1000.0 + 0.5);
    return true;
}

// Accumulates a per-window diagnostic average weighted by valid sample/frame count so
// short 5 ms urgent feedback windows do not outweigh 100 ms regular windows.
inline void AccumulateWeightedDiagSample(double& weightedSum, uint32_t& totalWeight,
                                         double windowAvg, uint32_t windowWeight) {
    if (!std::isfinite(windowAvg) || windowWeight == 0) return;
    weightedSum += windowAvg * double(windowWeight);
    totalWeight += windowWeight;
}

// P4: poll VideoReassembler::Expire() on a 20 ms cadence independent of the 100 ms regular
// feedback interval so LAN VR 80 ms reassembly timeouts trigger urgent feedback promptly.
inline constexpr int64_t kReassemblyExpirePollIntervalNs = 20'000'000LL;

inline int64_t StreamReassemblyExpireNs(uint8_t streamId, bool remote, bool vpn) {
    return (streamId == rc::kVrStreamId && !remote && !vpn) ? 80'000'000LL : 250'000'000LL;
}

inline bool ShouldPollReassemblyExpire(int64_t nowNs, int64_t& nextPollNs) {
    if (nextPollNs > 0 && nowNs < nextPollNs) return false;
    nextPollNs = nowNs + kReassemblyExpirePollIntervalNs;
    return true;
}

// Verifies that an incoming RCRV rendezvous control packet came from one of the configured
// rendezvous server endpoints (prevents off-path / LAN peer injection during remote setup).
inline bool IsAllowedRendezvousSource(const rc::NetAddress& from, const std::vector<rc::NetAddress>& rendezvous) {
    if (!from.valid()) return false;
    for (const auto& rv : rendezvous) {
        if (from == rv) return true;
    }
    return false;
}

// Verifies whether a candidate connection endpoint (port/IP) matches a known target endpoint
// (direct target, PC local addresses, or rendezvous-supplied peers).
inline bool IsKnownCandidateEndpoint(const rc::NetAddress& from, const rc::NetAddress& direct,
                                     const std::vector<rc::NetAddress>& pcLocalAddrs,
                                     const std::vector<rc::NetAddress>& peers) {
    if (!from.valid()) return false;
    if (direct.valid() && from == direct) return true;
    auto matchesList = [&](const std::vector<rc::NetAddress>& list) {
        for (const auto& a : list) {
            if (a == from) return true;
            if (a.valid() && a.v6 == from.v6 &&
                (a.v6 ? std::memcmp(a.ip6, from.ip6, 16) == 0 && a.scope == from.scope : a.ip == from.ip)) {
                return true;
            }
        }
        return false;
    };
    return matchesList(pcLocalAddrs) || matchesList(peers);
}

// Bounds handshake wait deadline extensions (WaitApproval / Welcome keepalives) to at most 150 s
// from initial Connect(), preventing infinite connection hangs from repeated WaitApproval replies.
inline int64_t ExtendConnectDeadlineNs(int64_t startNs, int64_t nowNs, int64_t extensionNs) {
    constexpr int64_t kMaxConnectDurationNs = 150'000'000'000LL;
    return std::min(nowNs + extensionNs, startNs + kMaxConnectDurationNs);
}

struct DiscoveredPc {
    bool viaVpn = false;  // it answered through a VPN, not on this network
    bool viaUsb = false;  // it answered over a USB cable
    std::string serverId;
    std::string name;
    std::string gpu;
    std::string version;
    std::string accountName;
    bool accountLinked = false;
    bool busy = false;
    rc::NetAddress address;
    int64_t lastSeenNs = 0;
};

class Discovery {
   public:
    ~Discovery() { Stop(); }
    void Start(const std::string& deviceId, const std::string& deviceName);
    void Stop();
    std::vector<DiscoveredPc> List();
    void ProbeNow() { m_probeNow = true; }
    // An address always asked directly: one typed in, or where a PC was last.
    void AddProbeTarget(const rc::NetAddress& a) {
        std::lock_guard lock(m_mutex);
        for (const auto& t : m_extraTargets)
            if (t == a) return;
        if (m_extraTargets.size() >= 4) m_extraTargets.erase(m_extraTargets.begin());
        m_extraTargets.push_back(a);
        m_probeNow = true;
    }
    // While someone's choosing a PC, also ask each address on this network directly: plenty of
    // routers and mesh systems drop broadcasts between devices. Not while streaming.
    void SetSearching(bool searching) { m_searching = searching; }
    // Pause background LAN/USB discovery probes and subnet sweeps while asleep or backgrounded.
    void SetPaused(bool paused) {
        if (m_paused.exchange(paused, std::memory_order_relaxed) && !paused) m_probeNow = true;
    }
    // A USB cable to the PC, as an Android network and its interface; 0 when there's none.
    void SetUsbNetwork(uint64_t handle, uint32_t ifIndex);

   private:
    void Run();
    rc::UdpSocket m_socket;
    std::thread m_thread;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_probeNow{true};
    std::atomic<bool> m_searching{false};
    std::atomic<bool> m_paused{false};
    std::string m_deviceId, m_deviceName;
    std::mutex m_mutex;
    std::map<std::string, DiscoveredPc> m_pcs;
    std::vector<rc::NetAddress> m_extraTargets;
    std::mutex m_usbMutex;
    rc::UdpSocket m_usbSocket;  // bound to the cable's network
    uint64_t m_usbHandle = 0;
    uint32_t m_usbIndex = 0;
};

// How to reach a PC.
struct ConnectTarget {
    std::string name;
    rc::NetAddress direct;                  // LAN address (discovery) if known
    bool viaVpn = false;                    // that address is reached through a VPN
    uint64_t usbNetwork = 0;                // that address is on the USB cable: its Android network
    // Remote (account) connection
    std::string cloudSession;
    std::string connectSecret;
    std::string sessionToken;                // authorizes us at the rendezvous ("relayToken" on the wire)
    std::vector<rc::NetAddress> rendezvous;  // the server's rendezvous, one per address family
    std::vector<rc::NetAddress> pcLocalAddrs;
};

class StreamClient {
   public:
    enum class State { Idle, Connecting, WaitingApproval, Connected, Failed };

    struct Callbacks {
        std::function<void(const json&)> onControl;                       // network thread
        std::function<void(rc::ReceivedFrame&&)> onVideoFrame;            // network thread
        std::function<void(const uint8_t*, size_t)> onAudio;              // network thread
        std::function<void(const rc::HapticsPayload&)> onHaptics;         // network thread
    };

    ~StreamClient() { Disconnect(); }

    void SetCallbacks(Callbacks cb) { m_cb = std::move(cb); }
    void Connect(const ConnectTarget& target, const json& hello);
    // The headset's identity, for proving it's the headset the PC trusts.
    void SetIdentity(const rc::crypto::IdentitySeed& seed) { m_identity = seed; m_hasIdentity = true; }
    // The PC's optional diagnosis short code ("diagnosis" in server.info; TASK-OPLOGIC-FIX-
    // HMD-2026-11-22 §1.3, sent by the PC since A21). Empty when the PC didn't send one.
    void SetDiagnosis(const std::string& d) {
        std::lock_guard lock(m_mutex);
        m_diagnosis = d;
    }
    void Disconnect();

    State GetState() const { return m_state.load(); }
    std::string StatusText();
    std::string ServerName();
    bool IsRemote() const { return m_remote; }
    bool IsVpn() const { return m_vpn; }
    bool IsUsb() const { return m_usb; }

    // Thread-safe senders (no-ops when not connected).
    void SendControl(const json& message);
    size_t SendQueueChunks();  // chunks waiting to go out (0 when not connected)
    // With where the eyes look appended, for foveated encoding.
    // Optional parts go after the poses in this order: gaze, battery, controller aim.
    void SendTracking(const rc::TrackingPayload& t, const rc::GazePayload* gaze = nullptr, const rc::BatteryPayload* battery = nullptr,
                      const rc::ControllerAimPayload* aim = nullptr);
    void SendBody(const rc::BodyTrackingPayload& b);
    void SendFace(const rc::FaceTrackingPayload& f);
    void SendHandSkeleton(const rc::HandSkeletonPayload& h);
    void SendPointer(const rc::PointerPayload& p);
    void SendAudio(const uint8_t* data, size_t size);
    void SendFeedback();

    rc::ConnectionStats Stats();
    int64_t ClockOffsetNs();  // PC - headset
    bool HasClockOffset();
    void RequestKeyframe(uint8_t streamId);
    void ResetStream(uint8_t streamId);
    // Drops a stream that will not come back, including its pending keyframe request.
    void DropStream(uint8_t streamId);

   private:
    void DisconnectLocked();
    void Run(ConnectTarget target, json hello);
    void HandleRendezvous(const uint8_t* data, size_t size, const rc::NetAddress& from, const ConnectTarget& target);
    void OnPacket(rc::PacketType type, const uint8_t* payload, size_t size);
    bool PollReassemblyTimeouts(int64_t nowNs);

    Callbacks m_cb;
    std::atomic<State> m_state{State::Idle};
    std::atomic<bool> m_running{false};
    rc::crypto::IdentitySeed m_identity{};
    bool m_hasIdentity = false;
    std::mutex m_lifecycleMutex;
    std::thread m_thread;
    rc::UdpSocket m_socket;
    std::mutex m_mutex;
    std::unique_ptr<rc::Connection> m_connection;
    std::string m_status;
    std::string m_serverName;
    // Connect-timeout statuses resolve through the string table at read time (StatusText,
    // called on the main thread): Tr() on the network thread would race SetLanguage.
    bool m_statusFromConnectTimeout = false;
    std::string m_diagnosis;  // PC's optional "diagnosis" short code from server.info
    bool m_remote = false;
    bool m_vpn = false;
    bool m_usb = false;
    std::vector<rc::NetAddress> m_peers;  // PC addresses learned from the rendezvous
    bool m_rvRegistered = false;

    // Queueing delay: each frame's arrival minus the PC's send time. The two clocks
    // differ by an unknown constant, so only the excess over the lowest value of the
    // last 10 s means anything: that is how long the frame waited in queues on the way.
    struct DelayTracker {
        static constexpr int kBuckets = 10;  // of one second each
        int64_t bucketMin[kBuckets];
        int64_t bucketStartNs = 0;
        int bucket = -1;
        double sumNs = 0;  // relative to the baseline at the time
        uint32_t count = 0;
        // A81 M3 (TASK-A81-LATENCY-BUDGET-UNITS-2026-11-23): the 10 s window minimum the
        // relative queue is measured against - the self-rebasing baseline. Recorded in Add
        // for the local log only; never fed back, never sent (M3 note in stream_client.cpp).
        int64_t lastBaseNs = 0;  // 0 until the first frame with PC send metadata
        void Add(int64_t delayNs, int64_t nowNs);
        float TakeQueueMs();  // average over the frames since the last call; -1 without any
    };
    struct StreamRx {
        std::shared_ptr<rc::VideoReassembler> reassembler;
        uint64_t generation = 0;
        DelayTracker delay;
        bool keyframeRequested = false;
        double decodeMs = 0;
        double latencyMs = 0;
        uint32_t lastGoodFrame = 0;  // from the decoder, for loss recovery
    };
    std::mutex m_streamsMutex;
    std::map<uint8_t, StreamRx> m_streams;
    std::map<uint8_t, uint64_t> m_streamGenerations;
    std::map<uint8_t, bool> m_pendingKeyframe;
    std::atomic<bool> m_feedbackNow{false};  // a loss: tell the PC without waiting for the next tick
    int64_t m_lastFeedbackNs = 0;  // start of the current feedback window

    // Diagnostics only: one-second local log of what the VR stream actually received.
    // Accumulated from the same feedback windows already computed for the PC, so the
    // headset's logcat alone shows the receive side. No wire or control change.
    int64_t m_rxDiagStartNs = 0;
    uint64_t m_rxDiagBytes = 0;  // bytes need 64 bits for a 1 s high-rate window
    uint32_t m_rxDiagFragRecv = 0, m_rxDiagFragLost = 0, m_rxDiagFragRecovered = 0;
    uint32_t m_rxDiagFramesLost = 0, m_rxDiagSamples = 0, m_rxDiagQueueSamples = 0;
    // Each of the three averages below is divided by its own weight: a window that carries no
    // figure for one of them must not pull that average down.
    uint32_t m_rxDiagDecodeSamples = 0, m_rxDiagNetworkSamples = 0, m_rxDiagLatencySamples = 0;
    double m_rxDiagQueueMs = 0, m_rxDiagDecodeMs = 0, m_rxDiagNetworkMs = 0, m_rxDiagLatencyMs = 0;
    // A81 M3: newest DelayTracker base of the VR stream, in ms - the raw cross-clock
    // difference (firstFragmentNs - pcEncodeEndNs), so its magnitude is the unknown
    // clock offset and its sign may be negative: exactly the fact the log must show.
    double m_rxDiagBaseMs = 0;
    bool m_rxDiagBaseSeen = false;  // false until a window actually measured one
    // Converts a decode duration in milliseconds to bounded microseconds, and guards the ring with
    // m_decodeMutex so writers and TakeDecodeQuantiles() cannot race on indices or sample slots.
    static constexpr size_t kDecodeRing = 512;
    std::mutex m_decodeMutex;
    uint32_t m_decodeIdx = 0, m_decodeCount = 0;
    std::atomic<bool> m_decodeQuantilesOn{false};
    std::array<uint32_t, kDecodeRing> m_decodeRing{};  // decode cost, microseconds

   public:
    // Reported by the app for the feedback packets.
    void ReportDecode(uint8_t streamId, double decodeMs, double latencyMs);
    void SetLastGoodFrame(uint8_t streamId, uint32_t frame);
    // ROUND20 L17: decode p50/p95 over the last second, when the headset's diagnostics
    // switch arms it; returns {-1, -1} when off or no samples this window.
    struct DecodeQuantiles {
        double p50 = -1.0;
        double p95 = -1.0;
        double p99 = -1.0;
    };
    void SetDecodeQuantiles(bool on);
    std::pair<double, double> TakeDecodeQuantiles();
    // A read-only p50/p95/p99 snapshot from the 512-sample decode ring. Peek, not Take: the
    // ring is left as it is.
    DecodeQuantiles PeekDecodeQuantiles();
    // R3: one per-frame decode cost from the VR decoder's output thread (the old feed point
    // was the ~1 Hz feedback window average, which made p50 and p95 the same number).
    void FeedDecodeSample(double decodeMs);
};

}  // namespace rv
