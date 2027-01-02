// One connected headset: control protocol, desktop & VR video streams,
// input injection and audio in both directions.
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../capture/monitors.h"
#include "../input/ime_state.h"
#include "../net/stream_server.h"
#include "../settings.h"  // A84: EffectiveSettings works on a Settings snapshot
#include "../util.h"
#include "rc/auto_tune.h"
#include "rc/autoscale.h"
#include "rc/connection.h"
#include "rc/device_tune.h"
#include "rc/protocol.h"
#include "rc/stream_governor.h"

namespace rcs {

// Defined in settings.cpp: PICO's model codes ("A8110") read as product names ("PICO 4").
std::string HeadsetName(const std::string& model);

class DesktopStream;
class VrStream;
class AudioStreamer;
class MicPlayer;

struct ClientCaps {
    std::string controllerProfiles[2];
    bool h264 = true, hevc = true, hevc10 = false, av1 = false, av110 = false;
    uint32_t maxDecodeWidth = 4096, maxDecodeHeight = 4096;
    uint32_t maxFpsAtMaxRes = 0;  // ROUND18 L3: headset's measured fps ceiling at max size, 0 = unknown
    std::vector<float> refreshRates{72, 90};
    uint32_t recommendedEyeWidth = 1832, recommendedEyeHeight = 1920;  // 100% of the resolution: the panel (the runtime's recommended size before 1.2.0)
    float fovTan[2][4] = {{1.0f, 0.9f, 0.95f, 1.1f}, {0.9f, 1.0f, 0.95f, 1.1f}};
    float ipd = 0.063f;
    // Phase 2 Track A: optional Hello extensions (absent on old APKs -> safe defaults).
    uint32_t panelWidth = 0;
    uint32_t panelHeight = 0;
    int32_t androidSdk = 0;
    rc::DecoderStack decoderStack = rc::DecoderStack::Unknown;
};

struct ClientStreamSettings {
    std::string codec = "auto";
    bool tenBit = false;
    bool frameGeneration = false;
    std::string vrQuality = "high";   // low | medium | high | ultra | godlike (headsets before 1.1.0)
    float vrScale = 0;                // pixels per eye against the headset's own; 0 = from vrQuality
    bool matchSteamVr = false;        // stream at the size SteamVR renders at
    bool gazeFoveation = false;       // foveated encoding around where the eyes look
    float foveaSize = 0.0f;           // 0 = follow PC / auto, or [0.20, 0.80]
    float foveaPeriphery = 0.0f;      // 0 = follow PC / auto, or [0.25, 0.80]
    int debugEncodeScalePct = 0;      // ROUND20 L17: the headset's force_encode_scale debug switch (0 off)
    bool eyesTracked = true;          // false: the headset can't track them; fixed at the lens centre
    float refreshRate = 72;  // ROUND18 L4 default (was 90); 90 stays available
    int vrBitrateMbps = 0;            // 0 = PC default
    int desktopBitrateMbps = 0;
    int desktopFps = 0;
    bool adaptiveBitrate = true;
    int streamProfile = 1;             // Legacy wire field; A86: ignored, tuner owns the live rung.
    bool streamAudio = true;
    bool micPassthrough = true;
    int micNoiseSuppression = 1;     // 0 = off, 1 = light (default), 2 = strong
    float micNoiseStrength = 0.50f;  // 0.0 .. 1.0
    float micVolume = 1.0f;          // 0.0 .. 3.0
    bool micMonitor = false;
};

class ClientSession : public std::enable_shared_from_this<ClientSession> {
   public:
    // streamSocket: R32 P0-4. rc::Connection stores a raw UdpSocket* (shared/ is frozen), and the
    // streams that transmit on it outlive Close through the retire pool, so the session holds one
    // counted reference and the socket object cannot be freed underneath them.
    ClientSession(std::unique_ptr<rc::Connection> connection, const HelloInfo& hello, std::string clientPkHex,
                  std::vector<uint8_t> welcome, bool remote, bool vpn,
                  std::shared_ptr<rc::UdpSocket> streamSocket);
    ~ClientSession();

    void Start();
    void Close(const std::string& reason);
    // R32 P1-6 (report P1-G): the headset did not go away, another session took it over. The
    // disconnect-only global side effects (bridge headset flag, default audio devices, released keys)
    // belong to whoever owns the headset next, so a replaced session must not run them: the new
    // session's Start is queued right behind this Close and would otherwise be undone.
    void MarkReplaced() { m_replaced.store(true, std::memory_order_relaxed); }
    bool Replaced() const { return m_replaced.load(std::memory_order_relaxed); }

    void HandleDatagram(const uint8_t* data, size_t size, const rc::NetAddress& from);
    void Tick(int64_t nowNs);

    const std::string& DeviceId() const { return m_hello.deviceId; }
    const std::string& DeviceKey() const { return m_hello.deviceKey; }
    const std::string& DeviceName() const { return m_hello.deviceName; }
    const std::string& Model() const { return m_hello.model; }
    // "PICO 4" instead of "A8110"; the device's own name when nothing better is known.
    std::string DisplayName() const {
        const std::string name = HeadsetName(m_hello.model);
        return name.empty() ? m_hello.deviceName : name;
    }
    const std::string& ClientPublicKeyHex() const { return m_clientPk; }
    const std::vector<uint8_t>& WelcomePacket() const { return m_welcome; }
    int64_t LastReceiveNs() const { return m_connection->LastReceiveNs(); }
    bool PeerDisconnected() const { return m_connection->PeerDisconnected(); }
    bool IsRemote() const { return m_remote; }
    rc::Connection* Connection() { return m_connection.get(); }

    void SendControl(const json& message);
    json StatusJson();

    // Called by the VR stream when the producer state changes.
    void NotifyVrState(const std::string& state, const std::string& producer, const std::string& app,
                       const std::string& error = {}, const std::string& errorKey = {});
    void OnSettingsChanged(const json& changed);
    void OwnSyncedSettings(const json& changed);
    // Rebuild streams affected by build-time settings; live picture-tier moves do not call this.
    void OnStreamProfileChanged();
    void OnExternalGaze(const rc::GazePayload& gaze);
    void OnMonitorsChanged();
    // ROUND19 T3: the user's manual reset is the only way the autoscale ladder
    // climbs back to 100 %; the rebuilt stream picks the new level up on the hot path.
    void ResetAutoscale();

    rc::VideoCodec ChooseCodec(bool forVr, const Settings& pc) const;
    ClientCaps Caps();
    ClientStreamSettings StreamSettings();
    // The synced values the PC UI should show: PC-owned keys come from the saved
    // settings, headset-owned keys from this session. Never writes anything back.
    json SyncedSettingsForUi();

   private:
    void OnControl(const std::string& text);
    void OnPacket(rc::PacketType type, const uint8_t* payload, size_t size);
    void WorkerLoop();
    void HandleMessage(const json& m);
    void Enqueue(json message);
    void EnqueueLocked(json message);
    void ScheduleVideoRestart(bool vr, bool desktop);

    void SendServerInfo();
    void SendMonitors();
    // The PC's diagnostic-log gate and verbosity tier as one control message
    // (rc::msg::kLogControl): {"record": bool, "level": 0 minimal / 1 standard /
    // 2 full}. Sent from the end of SendServerInfo(), so it goes out once when the
    // session comes up (the worker's greet) and again for every settings change -
    // OnSettingsChanged enqueues the coalescing "_serverInfo" that lands there. That
    // is what makes the headset's own file log, the one it relays back over kHmdLog,
    // be written at the tier the user picked here.
    void SendLogControl();
    void StartDesktop(const json& m);
    void StopDesktop();
    // Tears old desktop streams down off the session worker thread: DesktopStream::Stop joins
    // its capture/encode thread, which can take seconds after a GPU device loss.
    void RetireDesktopStreams(std::map<uint8_t, std::shared_ptr<DesktopStream>> old);
    // R32: one lifetime rule for every subsystem (desktop/VR/audio/microphone).
    //  - Quiet(): flags + wake-ups only, no join, so a thread that is about to block for seconds
    //    never runs inside the session's FIFO teardown queue (P0-C).
    //  - Retire(): hands the object to a pool thread that owns it (plus the session, hence the
    //    connection its streams transmit on) until its blocking destructor is done (P0-1).
    //  - Adopt*(): installs into the member only while the session is still open, re-checking
    //    m_closed inside the same m_mutex section; a closed session refuses, so a worker that woke
    //    after Close can never leave a live stream nobody owns (P0-2).
    template <typename T>
    void Retire(std::shared_ptr<T> obj) {
        RetireObject(std::static_pointer_cast<void>(std::move(obj)));
    }
    void RetireObject(std::shared_ptr<void> obj);
    bool AdoptVr(const std::shared_ptr<VrStream>& vr);
    bool AdoptAudio(const std::shared_ptr<AudioStreamer>& audio, const std::shared_ptr<MicPlayer>& mic);
    bool AdoptDesktops(const std::map<uint8_t, std::shared_ptr<DesktopStream>>& created);
    // A copy of m_vr taken under m_mutex, for the call sites that run without the lock (the read
    // itself must not be done on the member: Close may swap it out at any instant).
    std::shared_ptr<VrStream> VrOf();
    void StartVr();
    void StopVr();
    void RestartVr();
    void RestartVideoForProfile(bool vr, bool desktop);
    void LaunchSteamVr();
    void UpdateAudio();
    bool ApplyClientInfo(const json& m);
    bool AdoptHeadsetOwnedSettingsLocked(const ClientStreamSettings& settings,
                                         const std::map<std::string, json>& owned);
    void LoadPersistedPcOwnership();
    // Caller holds m_syncMutex, not m_mutex: the store write runs before m_mutex is
    // taken for the short member updates.
    bool EnableAutoFoveationLocked();
    void HandleHmdLog(const json& m);
    void CloseHmdLogs();
    // PLAN-AUTO-TUNE P1: the one-per-session capability summary (read-only) and
    // the decision layer behind Settings::autoTune (A84: default ON - settings.h;
    // an install that turns it off is the pre-A84 branch, in which nothing here
    // runs). RunAutoTune
    // runs from the kStats handler, which passes its m_mutex unique_lock and the
    // settings snapshot taken before locking; LogAutoCapability from the
    // kClientInfo handler. A84b §1: the enable decision is stored in rc::AutoTune
    // (fed here from the settings snapshot), and the kStats handler calls
    // RunAutoTune on every tick whatever the switch says. Any settings-store write
    // inside RunAutoTune releases m_mutex first (then takes m_syncMutex).
    void LogAutoCapability();
    void RunAutoTune(std::unique_lock<std::mutex>& lock, const Settings& pc);
    // A86b: the picture tier is session state owned by the tuner - no slider, no
    // floor, no settings write-back. The Locked variant runs with m_mutex held
    // (RunAutoTune); the other takes it (the stream builds). -1 means "not chosen
    // yet" and resolves to 1 (balanced), the starting rung, not a lower bound.
    int EffectiveProfile();
    int EffectiveProfileLocked();
    // A stream-build snapshot with the effective rung substituted: identical to the
    // saved settings except for streamProfile. Takes m_mutex, so it must not be
    // called from under it (RunAutoTune uses EffectiveProfileLocked for that).
    Settings EffectiveSettings(const Settings& pc);
    // The headset's adaptive-bitrate pick is PC-backed and wins unless a newer PC
    // write exists. Used on both first connect and later changes. Returns true if written back.
    bool AdoptHeadsetOwnedSettings();
    void MeasurePoseWait(int64_t receivedNs);
    json OwnedSettingsJson(json* revisions = nullptr);

    std::unique_ptr<rc::Connection> m_connection;
    // Network thread only: newest accepted headset sampleTimeNs, used to discard late UDP packets.
    uint64_t m_lastTrackingSampleNs = 0;
    // Network thread only: how long each tracking packet waited for SteamVR to take a pose,
    // reported to the headset once a second (rc::msg::kVrPoseWait).
    std::vector<int64_t> m_poseWaits;
    int64_t m_poseWaitPeriodNs = 0, m_poseWaitSentNs = 0;
    int64_t m_lastStatsNs = 0;
    HelloInfo m_hello;
    std::string m_clientPk;
    // Headset log sync (rc::msg::kHmdLog), received on the network thread: the chunks
    // of each headset run land in their own file next to streamer.log.
    struct HmdLogSink {
        std::ofstream file;
        size_t bytes = 0;
        bool warned = false;
        bool done = false;
        // Tail of the last chunk that ended mid-line. The headset cuts its chunks on a
        // UTF-8 character boundary (rc::HmdLogBoundary), not on a newline, so the tier
        // filter cannot judge a line until its start has arrived (util_log_filter.h).
        // Bounded there, and dropped with the sink if the run ends without a "final".
        std::string carry;
    };
    std::mutex m_hmdLogsMutex;
    std::map<std::string, HmdLogSink> m_hmdLogs;
    std::vector<uint8_t> m_welcome;
    bool m_remote;    // through the account, with its proof
    bool m_vpn;       // no account, but through a tunnel
    bool m_slowPath;  // either way: smaller packets, a careful bitrate
    // R32 P0-4: counted reference to the stream socket rc::Connection sends on. It is what lets
    // StreamServer::Stop leave the handle open when a retired stream thread is still transmitting.
    std::shared_ptr<rc::UdpSocket> m_streamSocket;
    std::atomic<bool> m_closed{false};
    std::mutex m_inputMutex;  // serializes receive-thread injection with Close's ReleaseAll
    std::atomic<uint64_t> m_vrEpoch{0};
    std::atomic<bool> m_replaced{false};  // R32 P1-6: Close skips the disconnect-only globals
    std::mutex m_lifecycleMutex;
    std::condition_variable m_lifecycleCv;
    bool m_closeDone = false;
    // Set by WorkerLoop's exit guard. Close waits for it with a bound instead of joining a worker
    // that is stuck inside a message handler forever.
    bool m_workerDone = false;
    std::thread::id m_closingThread;
    std::thread::id m_workerThreadId;
    // AUTO LogOnly line throttle (same classification flapping across a tier edge).
    std::string m_lastAutoLogKey;
    int64_t m_lastAutoLogNs = 0;
    // "Let headsets use the mouse and keyboard": checked on every input event, so not a
    // settings snapshot each time.
    std::atomic<bool> m_inputAllowed{true};
    std::atomic<int64_t> m_lastExternalGazeNs{0};
    std::atomic<int64_t> m_lastBuiltinGazeNs{0};
    // Live eye-gaze arbitration cache. m_eyeGazeMutex is a leaf lock guarding m_builtinGaze
    // and m_externalGaze (and the timestamps written alongside them inside it): take it alone
    // and release it before locking m_mutex, never the reverse, and never call SettingsStore or
    // App while holding it. m_externalEyeAllowed mirrors Settings::externalEyeTracking so gaze
    // packet paths never snapshot the settings store under m_mutex.
    std::mutex m_eyeGazeMutex;
    rc::GazePayload m_builtinGaze{};
    rc::GazePayload m_externalGaze{};
    std::atomic<bool> m_externalEyeAllowed{false};
    void ReevaluateEyeGaze(int64_t nowNs);
    void ApplyInputSetting(bool announce);
    // While the headset may type, it is told when the input method of the window in front
    // changes (rc::msg::kImeState).
    void StartImeWatch();
    void StopImeWatch();
    input::ImeWatcher m_imeWatcher;

    // Control work happens off the network thread.
    std::thread m_worker;
    std::mutex m_queueMutex;
    std::condition_variable m_queueCv;
    std::deque<json> m_queue;
    bool m_restartVr = false, m_restartDesktop = false;
    int64_t m_restartDueNs = 0, m_lastSettingsRestartNs = 0;

    // Serializes settings-store writes and synced-settings ownership transitions
    // (OwnSyncedSettings, EnableAutoFoveationLocked, AdoptHeadsetOwnedSettings, the
    // settings half of ApplyClientInfo, SyncedSettingsForUi). m_mutex is never held
    // across SettingsStore calls: Snapshot/Update share the store mutex, and Update
    // holds it across the settings.json write, while the UDP receive thread locks
    // m_mutex for every pose/audio packet. Lock order: m_syncMutex before m_mutex.
    std::mutex m_syncMutex;
    std::mutex m_mutex;  // protects everything below; never held across SettingsStore I/O
    ClientCaps m_caps;
    ClientStreamSettings m_settings;
    rc::L7Autoscale m_autoscale;  // ROUND19 T3: stepped down by decode pressure, reset by hand
    rc::AutoTune m_autoTune;      // PLAN-AUTO-TUNE / A84b §1: Settings::autoTune is
                                  // fed in as Config::enabled by RunAutoTune, and the
                                  // layer is what goes inert - no gate at this site
    // A86b: the rung auto has put the live streams at (-1 = not chosen yet).
    // Guarded by m_mutex like m_autoTune. Nothing else writes it now: auto may move
    // it down under pressure and up with headroom, and the apply path is in-place
    // (A87), so no stream rebuild is involved.
    int m_autoProfileEff = -1;
    int64_t m_autoSignalLogNs = 0;  // the 30 s AUTO: signals cadence
    int64_t m_decodeBoundSinceNs = 0;        // continuous decode-over-budget streak for in-place Quality -> Balanced relief
    int64_t m_decodeProfileHoldUntilNs = 0;  // suppress ProfileUp back into Quality after a decode-bound step-down
    // AUTO dynamic governor (rc/stream_governor.h): QP floor / rate gate / queue brake
    // line follow the live telemetry. The three below are what was last handed to m_vr;
    // 0 / false / 0.0 mean the rung default applies.
    rc::StreamGovernor m_governor;
    uint32_t m_governorAppliedQpFloor = 0;
    bool m_governorAppliedRateGate = false;
    double m_governorAppliedQueueMs = 0.0;
    // The synced settings the PC currently owns (key -> the value it pushed). The
    // headset takes a key back by sending a different value for it.
    std::map<std::string, json> m_ownedSettings;
    uint64_t m_pcRevision = 0;
    std::map<std::string, uint64_t> m_pcKeyRevisions;
    uint64_t m_headsetSettingsUpdateRevision = 0;
    // A19 audit #5: when each synced key last announced its ownership move; a key
    // that just moved stays quiet for 10 s so a settings batch can't spam notices.
    std::map<std::string, int64_t> m_ownershipNoticeNs;
    std::vector<MonitorInfo> m_monitors;
    // R32 P0-1: shared_ptr, not unique_ptr. The receive thread (feedback, gaze, mic packets), the
    // OSC thread and the session worker read these under m_mutex while a teardown swaps them out;
    // a strong reference is what keeps an object alive for exactly as long as any thread may still
    // be inside one of its methods. The last holder is always a RetirePool task, never a reader.
    std::map<uint8_t, std::shared_ptr<DesktopStream>> m_desktop;  // by stream id
    std::shared_ptr<VrStream> m_vr;
    std::shared_ptr<AudioStreamer> m_audio;
    std::shared_ptr<MicPlayer> m_mic;
    std::string m_vrState = "idle";
    std::string m_vrProducer;
    std::string m_vrApp;
    std::atomic<int64_t> m_steamVrLaunchNs{0};
    // SteamVR compositor watchdog (session worker thread only). After a long GPU/sync stall
    // SteamVR's own watchdog can kill vrcompositor.exe while vrserver/vrmonitor stay up:
    // IsRunning() still reports true and the bridge still names SteamVR as producer, so
    // LaunchSteamVr() has nothing to restart and the launch timer ends in a dead end. These
    // track how long the compositor has been missing and bound the automatic restarts.
    int64_t m_vrCompositorMissingSinceNs = 0;
    int64_t m_vrAutoRestartWindowNs = 0;
    int m_vrAutoRestartCount = 0;
    // Matching SteamVR's resolution: the size the VR stream was started for, a new one
    // SteamVR has rendered at since, for how many ticks (s) it held, and when the stream
    // last restarted to follow one.
    uint32_t m_vrMatchedWidth = 0, m_vrMatchedHeight = 0;
    uint32_t m_vrSeenWidth = 0, m_vrSeenHeight = 0;
    int m_vrSeenTicks = 0;
    int64_t m_vrFollowedNs = 0;
    void FollowSteamVrResolution();
    int64_t m_connectedAtNs = 0;
    json m_clientStats;
    uint32_t m_lastFramesLostSent = 0;  // sender's cumulative framesLost at the previous _tick report
    bool m_shotActive = false;
    std::string m_shotName;
    // Written as the chunks arrive, not kept in memory: a screenshot can be a few megabytes,
    // and a dropped session must not leave half a picture behind under the real name.
    std::ofstream m_shotFile;
    std::string m_shotTemp;
    uint64_t m_shotCap = 0, m_shotWritten = 0;
    void ResetShot();
    uint32_t m_lastMouseMonitor = 0;
};

}  // namespace rcs
