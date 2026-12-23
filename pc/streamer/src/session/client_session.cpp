#include "client_session.h"
#include "../vr/face_share.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <chrono>
#include <cstdio>  // TASK-A80 M1: snprintf for the full-precision geometry readings
#include <cstring>

#include "../app.h"
#include "../audio/audio.h"
#include "../encode/encoder.h"
#include "../input/input_injector.h"
#include "../json_field.h"
#include "../settings.h"
#include "../stream/desktop_stream.h"
#include "../stream/foveator.h"
#include "../stream/stream_config.h"  // the settings -> config builders (TASK-COMBO-SWEEP-2026-11-21)
#include "../stream/vr_stream.h"
#include "../vr/steamvr.h"
#include "../vr/vr_bridge_host.h"
#include "rc/link_policy.h"
#include "rc/log_text.h"
#include "rc/platform.h"
#include "rc/settings_bounds.h"
#include "rc/stream_profile.h"

namespace rcs {

namespace {

// QualityScale and Align moved to stream/stream_config.h (the pure config builders;
// TASK-COMBO-SWEEP-2026-11-21) so the offline sweep shares the one definition.

// The most the stream takes of SteamVR's resolution, against the headset's panel (the slider on
// the headset stops there too): Virtual Desktop's highest. Headsets before 1.2.0 send their
// runtime's recommended size instead, smaller, and get less. A codec or decoder that can't take
// the size still brings it down below.
constexpr double kMaxVrScale = 1.5;

// A86b: `profileFloor=` stays in the periodic AUTO line and the tier-transition
// line byte-for-byte (analyze_dual.py reads by position). With the slider gone it
// is the tuner's START rung, not a user-set floor - a fixed 1 (balanced). Do not
// remove or rename the field just because the concept behind it was deleted.
constexpr int kStartRungForLog = 1;

// A86b: the settings-file escape hatch is gone (a stale "autoTune": false with no
// UI to reverse it was a silent trap). Remote support can still pin a rung with
// RINCAST_FORCE_RUNG=0|1|2; read once per process, never written to disk, and an
// invalid value is ignored rather than clamped into a different picture.
int ForcedRung() {
    static const int rung = [] {
        const char* text = std::getenv("RINCAST_FORCE_RUNG");
        if (!text || !*text) return -1;
        char* end = nullptr;
        const long value = std::strtol(text, &end, 10);
        return (end && *end == '\0' && value >= 0 && value <= 2) ? int(value) : -1;
    }();
    return rung;
}

// Input from the headset while this PC's setting says it may not use the mouse and keyboard. A
// headset keeps sending pointer moves, so this is said every few seconds at most, not per message.
void NoteInputRefused(const std::string& type) {
    static std::atomic<ULONGLONG> lastNoteMs{0};
    const ULONGLONG now = GetTickCount64();
    ULONGLONG prev = lastNoteMs.load(std::memory_order_relaxed);
    if (now - prev < 5000 || !lastNoteMs.compare_exchange_strong(prev, now, std::memory_order_relaxed)) return;
    RC_LOGI("Input: the headset sent '%s', but desktop input is turned off on this PC; nothing reached Windows",
            type.c_str());
}

float ReadEnvFovScale(const char* name) {
    char* raw = nullptr;
    size_t len = 0;
    if (_dupenv_s(&raw, &len, name) != 0 || !raw) return 1.0f;
    char* end = nullptr;
    const float v = std::strtof(raw, &end);
    while (end && (*end == ' ' || *end == '\t')) ++end;
    const bool valid = end && *end == '\0' && std::isfinite(v) && v >= 1.0f;
    std::free(raw);
    if (!valid) return 1.0f;
    return std::clamp(v, 1.0f, 1.35f);
}

// Experimental A/B switches (clamped to [1.0, 1.35]):
//   RINCAST_FOV_OVERSCAN   expands all 4 tangents uniformly
//   RINCAST_FOV_OVERSCAN_H expands L/R tangents only (preserves vertical PPD)
float FovOverscanScale() {
    static const float scale = ReadEnvFovScale("RINCAST_FOV_OVERSCAN");
    return scale;
}

float FovOverscanHScale() {
    static const float scale = ReadEnvFovScale("RINCAST_FOV_OVERSCAN_H");
    return scale;
}

// ---------------------------------------------------------------------------
// TASK-A80 stage M1: geometry SHAPE readings. Diagnostics only - nothing below
// changes a size, a field of view, or any decision (the card forbids it, and the
// fix is stage F, which waits for these numbers). Three shapes have to be read
// side by side, and no line ever printed two of them together:
//   announced - DisplayConfig.eyeWidth/eyeHeight, what SteamVR is told per eye
//   fov tan   - the fovTan spans, (tanL+tanR) / (tanU+tanD)
//   rendered  - Shared.renderedEyeWidth/Height, what the game really renders at
// fovTan prints at %.9g on purpose: the earlier %.3f print made the values look
// like they could have come from a lookup table (card 1, Q2).
// ---------------------------------------------------------------------------

// One eye's fovTan: the four raw tangents, their angles, the tan spans, their ratio.
static std::string A80FovShape(const float f[4]) {
    const double kRad = 180.0 / 3.14159265358979323846;
    const double tanH = double(f[0]) + double(f[1]);
    const double tanV = double(f[2]) + double(f[3]);
    char buf[512];
    snprintf(buf, sizeof(buf),
             "tan L%.9g R%.9g U%.9g D%.9g deg %.9g %.9g %.9g %.9g tanH %.9g tanV %.9g tanAspect %.9g",
             f[0], f[1], f[2], f[3], std::atan(double(f[0])) * kRad, std::atan(double(f[1])) * kRad,
             std::atan(double(f[2])) * kRad, std::atan(double(f[3])) * kRad, tanH, tanV,
             tanV > 0 ? tanH / tanV : 0.0);
    return std::string(buf);
}

static double A80TanAspect(const float f[4]) {
    const double tanV = double(f[2]) + double(f[3]);
    return tanV > 0 ? (double(f[0]) + double(f[1])) / tanV : 0.0;
}

// A82-M2: renders an enumerated refresh list in the same 60/72/90 shape the AUTO:
// capability line uses (LogAutoCapability) so the clamp WARN carries the whole list -
// with only the two ends a reader cannot tell a near-miss request from a wildly off
// list. Readings only.
static std::string A82RateList(const std::vector<float>& rates) {
    std::string out;
    for (float r : rates) {
        if (!out.empty()) out += '/';
        out += std::to_string(int(r + 0.5f));
    }
    return out;
}

// A94: the same rule StartVr applies when it builds the stream (see the Refresh clamp
// WARN there). A rate the device does not enumerate never reaches the encoder, so two
// requests that map to one effective rate describe one stream - comparing the raw
// numbers instead made the headset's panel-rate chase rebuild for nothing.
static float EffectiveRefreshRate(float requested, const std::vector<float>& rates) {
    return ResolveVrRefreshRate(requested, rates);
}

// The 1 s reading of all three aspects, from the session's existing 1 s tick. The WARN
// the card asks for is rate limited to 10 s because on the affected device the condition
// holds for the whole session (the driver cannot hot-change the resolution) - the aspects
// themselves stay in the 1 s INFO, so nothing is lost between warnings.
static void LogVrShapeReadings() {
    auto& bridge = App::Get().Bridge();
    const rcvr::DisplayConfig dc = bridge.LastConfig();
    if (!dc.eyeWidth || !dc.eyeHeight) return;  // no VR stream configured yet
    const double announced = double(dc.eyeWidth) / double(dc.eyeHeight);
    const double tan = A80TanAspect(dc.fovTan[0]);
    uint32_t rw = 0, rh = 0;
    const bool haveRendered = bridge.SteamVrEyeSize(rw, rh);
    const double rendered = haveRendered ? double(rw) / double(rh) : 0.0;
    const std::string renderedText = haveRendered ? std::to_string(rw) + "x" + std::to_string(rh) : "none yet";
    RC_LOGI("A80-M1 shape 1s: announced %ux%u aspect %.9g | fov e0 [%s] | rendered %s aspect %.9g"
            " | renderEye %ux%u (0x0 = following the headset's size, not SteamVR's)",
            dc.eyeWidth, dc.eyeHeight, announced, A80FovShape(dc.fovTan[0]).c_str(), renderedText.c_str(), rendered,
            dc.renderEyeWidth, dc.renderEyeHeight);
    // The two 2 % tests the card names. They gate THIS WARNING and nothing else - no
    // value here feeds back into dc, the encoder, or the driver.
    const bool fovOff = tan > 0 && std::fabs(announced - tan) / tan > 0.02;
    const bool renderOff = haveRendered && std::fabs(rendered - announced) / announced > 0.02;
    if (!fovOff && !renderOff) return;
    static thread_local int64_t lastWarnNs = 0;
    const int64_t now = rc::NowNs();
    if (lastWarnNs && now - lastWarnNs < 10'000'000'000LL) return;
    lastWarnNs = now;
    RC_LOGW("A80-M1 SHAPE MISMATCH (announced %.9g vs fov-tan %.9g vs rendered %.9g): %s%s", announced, tan, rendered,
            fovOff ? "announced-vs-fov-tan over 2%, " : "", renderOff ? "announced-vs-rendered over 2%" : "");
}

bool ReadPcRevision(const json& value, uint64_t& revision) {
    if (value.is_number_unsigned()) {
        revision = value.get<uint64_t>();
    } else if (value.is_number_integer()) {
        const auto parsed = value.get<int64_t>();
        if (parsed < 0) return false;
        revision = uint64_t(parsed);
    } else {
        return false;
    }
    return revision < UINT64_MAX;
}

bool ReadSettingsUpdateRevision(const json& message, uint64_t& revision, bool& present) {
    const auto field = message.find("settingsUpdateRevision");
    present = field != message.end();
    if (!present) return true;
    if (field->is_number_unsigned()) {
        revision = field->get<uint64_t>();
    } else if (field->is_number_integer()) {
        const auto value = field->get<int64_t>();
        if (value <= 0) return false;
        revision = uint64_t(value);
    } else {
        return false;
    }
    return revision > 0 && revision < UINT64_MAX;
}

bool HasSettingsSnapshot(const json& message) {
    const auto settings = message.find("settings");
    return settings != message.end() && settings->is_object() && !settings->empty();
}

bool ValidSettingsUpdateEnvelope(const json& message, const std::map<std::string, uint64_t>& issuedRevisions) {
    uint64_t sequence = 0;
    bool present = false;
    if (!ReadSettingsUpdateRevision(message, sequence, present)) return false;
    if (const auto settings = message.find("settings"); settings != message.end()) {
        if (!settings->is_object()) return false;
        for (const char* key : kSessionSyncedKeys) {
            const auto value = settings->find(key);
            if (value != settings->end() && !ValidSyncedSettingValue(key, *value)) return false;
        }
    }
    for (const char* field : {"_pcRevisions", "ackPcRevisions"}) {
        const auto revisions = message.find(field);
        if (revisions == message.end()) continue;
        if (!revisions->is_object()) return false;
        for (auto rev = revisions->begin(); rev != revisions->end(); ++rev) {
            uint64_t parsed = 0;
            if (!ReadPcRevision(rev.value(), parsed)) return false;
            const auto issued = issuedRevisions.find(rev.key());
            const uint64_t upperBound = issued == issuedRevisions.end() ? 0 : issued->second;
            if (parsed > upperBound) return false;
        }
    }
    return true;
}

// A19 audit #5: readable names for the synced keys in the ownership notice.
std::string SyncedKeyTitle(const std::string& key) {
    if (key == rc::synced::kCodec) return "Video codec";
    if (key == rc::synced::kTenBit) return "10-bit color";
    if (key == rc::synced::kAdaptiveBitrate) return "Adaptive bitrate";
    if (key == rc::synced::kDesktopFps) return "Desktop frame rate";
    if (key == rc::synced::kStreamProfile) return "Quality profile";
    return key;
}

// A19 audit #10: one short code for "what's wrong on this PC", for headsets that
// surface server.info's diagnosis. Derived from the same checks the PC page's
// health() makes (firewall, USB adapter, SteamVR, the account relay); first match
// wins; empty = nothing to say, and the key stays off the message.
std::string DiagnosisCode() {
    const json fw = App::Get().FirewallJson();
    if (!fw.value("otherNetworksOpen", true)) return "firewall";
    if (!fw.value("usbAdapter", std::string()).empty() && !fw.value("usbOpen", true)) return "usb";
    if (!steamvr::IsRunning()) return "steamvrDown";
    const json cloud = App::Get().Cloud().StatusJson();
    if (cloud.value("signedIn", false) && cloud.value("allowRemote", false) &&
        cloud.value("status", std::string()) == "error")
        return "remoteDown";
    return {};
}

}  // namespace

ClientSession::ClientSession(std::unique_ptr<rc::Connection> connection, const HelloInfo& hello,
                             std::string clientPkHex, std::vector<uint8_t> welcome, bool remote, bool vpn,
                             std::shared_ptr<rc::UdpSocket> streamSocket)
    : m_connection(std::move(connection)),
      m_hello(hello),
      m_clientPk(std::move(clientPkHex)),
      m_welcome(std::move(welcome)),
      m_remote(remote),
      m_vpn(vpn),
      m_slowPath(remote || vpn),
      // R32 P0-4: rc::Connection holds the stream socket by pointer (shared/ is frozen), so this session
      // - and every stream thread outliving Close through the retire pool - keeps the object alive.
      m_streamSocket(std::move(streamSocket)) {
    m_connectedAtNs = rc::NowNs();
    m_connection->SetControlHandler([this](const std::string& text) { OnControl(text); });
    m_connection->SetPacketHandler(
        [this](rc::PacketType type, const uint8_t* p, size_t n) { OnPacket(type, p, n); });
    LoadPersistedPcOwnership();
    if (hello.raw.contains("display") || hello.raw.contains("decoders")) {
        json initialInfo = hello.raw;
        initialInfo.erase("_pcRevisions");
        initialInfo.erase("ackPcRevisions");
        ApplyClientInfo(initialInfo);
    }
    m_inputAllowed = SettingsStore::Get().Snapshot().desktopInput;
}

void ClientSession::LoadPersistedPcOwnership() {
    const Settings pc = SettingsStore::Get().Snapshot();
    const json values = pc.ToJson(true);
    m_pcRevision = pc.syncedSettingsRevision ? pc.syncedSettingsRevision : SyncedSettingsRevisionEpoch();
    for (const char* key : kSessionSyncedKeys) {
        const auto revision = pc.syncedSettingRevisions.find(key);
        if (revision != pc.syncedSettingRevisions.end() && revision->second < UINT64_MAX)
            m_pcKeyRevisions[key] = revision->second;
        const auto owner = pc.syncedSettingOwners.find(key);
        // Rejected hello packets must not turn headset-owned persisted values into session defaults.
        if (std::string(key) == rc::synced::kCodec) m_settings.codec = pc.codec;
        else if (std::string(key) == rc::synced::kTenBit) m_settings.tenBit = pc.tenBit;
        else if (std::string(key) == rc::synced::kAdaptiveBitrate) m_settings.adaptiveBitrate = pc.adaptiveBitrate;
        else if (std::string(key) == rc::synced::kDesktopFps) m_settings.desktopFps = pc.desktopFps;
        else if (std::string(key) == "gazeFoveation") m_settings.gazeFoveation = pc.foveatedEncoding;
        else if (std::string(key) == "foveaSize") m_settings.foveaSize = pc.foveaSize;
        else if (std::string(key) == "foveaPeriphery") m_settings.foveaPeriphery = pc.foveaPeriphery;
        else if (std::string(key) == "streamAudio") m_settings.streamAudio = pc.streamAudio;
        else if (std::string(key) == "micPassthrough") m_settings.micPassthrough = pc.micPassthrough;
        else if (std::string(key) == "micNoiseSuppression") m_settings.micNoiseSuppression = std::clamp(pc.micNoiseSuppression, 0, 2);
        else if (std::string(key) == "micNoiseStrength") m_settings.micNoiseStrength = std::clamp(pc.micNoiseStrength, rc::bounds::kMicNoiseStrengthMin, rc::bounds::kMicNoiseStrengthMax);
        else if (std::string(key) == "micVolume") m_settings.micVolume = std::clamp(pc.micVolume, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax);
        else if (std::string(key) == "micMonitor") m_settings.micMonitor = pc.micMonitor;
        if (owner == pc.syncedSettingOwners.end() || owner->second != "pc") continue;
        const std::string uiKey = std::string(key) == "gazeFoveation" ? "foveatedEncoding" : key;
        m_ownedSettings[key] = values.at(uiKey);
        if (!m_pcKeyRevisions.count(key)) m_pcKeyRevisions[key] = m_pcRevision;
    }
}

bool ClientSession::EnableAutoFoveationLocked() {
    // Caller holds m_syncMutex, not m_mutex: the store write (disk I/O) runs before
    // m_mutex is taken for the short member updates below.
    uint64_t revision = 0;
    if (!SettingsStore::Get().Update([&](Settings& s) {
            revision = ApplyPcSettingsEdit(s, json{{"foveatedEncoding", true}});
        }))
        return false;
    std::lock_guard lock(m_mutex);
    m_pcRevision = revision;
    m_ownedSettings["gazeFoveation"] = json(true);
    m_pcKeyRevisions["gazeFoveation"] = revision;
    m_settings.gazeFoveation = true;
    return true;
}

// Picks up the setting. With announce, tells the headset when it changed, so a click that does
// nothing isn't a mystery.
void ClientSession::ApplyInputSetting(bool announce) {
    const bool allowed = SettingsStore::Get().Snapshot().desktopInput;
    const bool was = m_inputAllowed.exchange(allowed);
    if (!allowed && was) input::ReleaseAll();  // nothing stays held down
    // The headset's keyboard shows the input method only while it can type.
    if (allowed) StartImeWatch();
    else StopImeWatch();
    if (allowed != was) RC_LOGI("Input: desktop input for this headset turned %s", allowed ? "on" : "off");
    if (announce && allowed != was) {
        SendControl({{"type", rc::msg::kNotice},
                     {"level", "info"},
                     {"key", allowed ? "notice.inputAllowed" : "notice.inputDisabled"},
                     {"text", allowed ? "This PC now lets the headset use its mouse and keyboard."
                                      : "This PC turned off the headset's mouse and keyboard. You can still watch."}});
    }
}

ClientSession::~ClientSession() { Close("destroyed"); }

void ClientSession::Start() {
    {
        std::lock_guard lock(m_lifecycleMutex);
        if (m_closed.load() || m_worker.joinable()) return;
        m_workerDone = false;
        m_worker = std::thread([this] {
            // R32: said from inside the thread as well. The assignment below happens only once
            // std::thread's constructor returned, and a worker already running its first message could
            // otherwise call Close before anyone knows which thread it is.
            {
                std::lock_guard inner(m_lifecycleMutex);
                m_workerThreadId = std::this_thread::get_id();
            }
            WorkerLoop();
        });
        m_workerThreadId = m_worker.get_id();
    }
    if (m_inputAllowed.load()) StartImeWatch();
    // Said once per session: what follows in the log about input reads against this.
    {
        std::wstring pipePath;
        uint8_t nonce[16]{};
        const char* captureHost = input::IsCaptureHostConnected()
                                      ? "connected"
                                      : (input::GetCaptureHostConfig(pipePath, nonce)
                                             ? "configured, not connected yet"
                                             : "not configured (is RinCastService running?)");
        RC_LOGI("Input route for this headset: desktop input %s; the streamer %s as administrator; CaptureHost %s",
                m_inputAllowed.load() ? "allowed" : "turned off", IsElevated() ? "runs" : "does not run",
                captureHost);
    }
}

void ClientSession::StartImeWatch() {
    std::lock_guard lock(m_lifecycleMutex);
    if (m_closed.load(std::memory_order_acquire) || m_imeWatcher.Running()) return;
    m_imeWatcher.Start([this](const input::ImeState& state) {
        SendControl({{"type", rc::msg::kImeState}, {"mode", state.ModeName()}, {"lang", state.lang}});
    });
}

void ClientSession::StopImeWatch() {
    // ImeWatcher serializes Start/Stop on its own mutex and its Stop latches m_stop before joining
    // (ime_state.cpp), so the sink callback running on the watcher thread cannot be waiting on this
    // mutex. Holding m_lifecycleMutex across that join buys no exclusion and only stalls every other
    // m_lifecycleMutex holder (Close included) for as long as the sink is blocked in SendControl.
    m_imeWatcher.Stop();
}

void ClientSession::Close(const std::string& reason) {
    // R32 P1-7: one reference for the whole call. Close runs on the teardown thread, on the UI
    // thread and sometimes on this session's own worker, and the caller's shared_ptr is not always
    // the thing keeping `this` alive: with a reference in this frame the object cannot be freed
    // before the last line below ran, whatever the other owners do meanwhile. weak_from_this() is
    // empty only inside ~ClientSession, where no other owner is left to outlive the call - and that
    // frame keeps the object valid for everything below anyway.
    std::shared_ptr<ClientSession> selfKeepAlive = weak_from_this().lock();
    std::thread workerToJoin;
    bool firstClose = false;
    bool closedFromWorker = false;
    bool closeAlreadyDone = false;
    const auto selfId = std::this_thread::get_id();
    {
        std::lock_guard lock(m_lifecycleMutex);
        firstClose = !m_closed.exchange(true);
        const bool selfIsWorker = m_workerThreadId == selfId || (m_worker.joinable() && m_worker.get_id() == selfId);
        if (firstClose) {
            m_closingThread = selfId;
            if (m_worker.joinable()) {
                if (selfIsWorker) {
                    // Close called on the worker thread itself: never join/destroy a joinable
                    // std::thread from inside that thread; it exits as soon as this call returns.
                    m_worker.detach();
                    closedFromWorker = true;
                } else {
                    workerToJoin = std::move(m_worker);
                }
            } else if (selfIsWorker) {
                closedFromWorker = true;  // the worker was just created: same promise, nothing to detach
            }
        } else {
            closeAlreadyDone = m_closeDone;
            if (m_worker.joinable() && !selfIsWorker) workerToJoin = std::move(m_worker);
        }
    }
    // Stop after m_closed is latched and serialized with StartImeWatch so a concurrent
    // ApplyInputSetting(true) cannot restart the watcher after Close stopped it.
    StopImeWatch();
    if (!firstClose) {
        // R32 P1-9: a repeat close is what the bounded waits above leave behind - the reaper still
        // joining a wedged worker, the UI's disconnect button, ~ClientSession. It has to be visible in
        // the log as such: the reasons differ, and a second full teardown here would be a bug.
        RC_LOGW("Session already closing (%s asked again, first close %s)", reason.c_str(),
                closeAlreadyDone ? "finished" : "still running");
    }
    if (closedFromWorker)
        // R32 P1-9: no message handler closes its own session today, so this line should never appear.
        // If one ever does, the worker was detached instead of joined and the reference posted at the
        // end of this function is what keeps this object alive under its own stack.
        RC_LOGW("Session closed from its own worker thread (%s)", reason.c_str());
    struct CloseDoneGuard {
        ClientSession* self;
        bool active;
        ~CloseDoneGuard() {
            if (!active) return;
            {
                std::lock_guard lock(self->m_lifecycleMutex);
                self->m_closeDone = true;
            }
            self->m_lifecycleCv.notify_all();
        }
    } closeDoneGuard{this, firstClose};
    if (firstClose) {
        RC_LOGI("Session with %s closed (%s)", m_hello.deviceName.c_str(), reason.c_str());
        m_connection->SendDisconnect();
        {
            std::lock_guard lock(m_queueMutex);
            m_queue.clear();
            m_restartVr = m_restartDesktop = false;
            m_restartDueNs = 0;
        }
        m_queueCv.notify_all();
    }
    if (workerToJoin.joinable()) {
        // The worker normally wakes on m_closed at once. If it is stuck inside a message
        // handler (device/encoder/stream teardown), wait only briefly: the cleanup below must
        // still run instead of Close deadlocking its caller forever.
        bool exited = false;
        {
            std::unique_lock lock(m_lifecycleMutex);
            exited = m_lifecycleCv.wait_for(lock, std::chrono::milliseconds(500), [this] { return m_workerDone; });
        }
        if (exited) {
            workerToJoin.join();
        } else {
            // R32 P0-3/P1-7: the join for a wedged worker goes to the retire pool, which owns both
            // the session reference and the thread handle until it is done. That makes the pool task
            // (never this thread, never the worker's own stack) the last holder, and it is counted, so
            // StreamServer::Stop can wait for it with a bound before it closes the socket.
            std::shared_ptr<ClientSession> keepAlive = selfKeepAlive;
            if (keepAlive && workerToJoin.get_id() != selfId) {
                auto worker = std::make_shared<std::thread>(std::move(workerToJoin));
                if (!RetirePool::Global().Post([worker, keepAlive]() mutable {
                        worker->join();
                        // Also wait for the close itself to finish its cleanup: touching the session
                        // from another thread must end before the last reference can drop. Bounded at
                        // kRetireWaitMs (net/teardown_queue.h), and past that the reference is kept -
                        // leaking it is the price of not freeing the object under a worker still
                        // inside a handler, which is the use-after-free this whole block exists for.
                        std::unique_lock lock(keepAlive->m_lifecycleMutex);
                        const bool cleaned = keepAlive->m_lifecycleCv.wait_for(
                            lock, std::chrono::milliseconds(kRetireWaitMs), [keepAlive] { return keepAlive->m_closeDone; });
                        lock.unlock();
                        if (!cleaned) {
                            RC_LOGW("Session cleanup still running after %d ms; its reference is kept", kRetireWaitMs);
                            new std::shared_ptr<ClientSession>(std::move(keepAlive));
                        }
                    })) {
                    if (worker->get_id() != std::this_thread::get_id()) worker->join();
                }
            } else {
                workerToJoin.join();  // the destructor path: no other owner can outlive this call
            }
        }
    }
    if (!firstClose) {
        // R32 P1-9: bounded. The first closer now waits only on bounded things (the 500 ms worker
        // wait, the slot swaps and the Quiet calls), so a timeout here means it is wedged in a
        // handler; giving up is safe because selfKeepAlive above keeps the object valid for it.
        std::unique_lock lock(m_lifecycleMutex);
        if (selfId != m_closingThread && selfId != m_workerThreadId) {
            if (!m_lifecycleCv.wait_for(lock, std::chrono::milliseconds(kRetireWaitMs), [this] { return m_closeDone; }))
                RC_LOGW("Session close still running after %d ms (%s)", kRetireWaitMs, reason.c_str());
        }
        return;
    }

    std::map<uint8_t, std::shared_ptr<DesktopStream>> desktop;
    std::shared_ptr<VrStream> vr;
    std::shared_ptr<AudioStreamer> audioOut;
    std::shared_ptr<MicPlayer> mic;
    {
        std::lock_guard lock(m_mutex);
        desktop.swap(m_desktop);
        vr.swap(m_vr);
        audioOut.swap(m_audio);
        mic.swap(m_mic);
    }
    // R32 P0-3: quiet the video streams first (flags + wake-ups only), then hand the blocking
    // teardown to the retire pool. Nothing in Close waits on a stream thread any more, so a wedged
    // old session can no longer hold up the next session's Start in the teardown FIFO.
    if (vr) vr->Quiet();
    RetireDesktopStreams(std::move(desktop));
    Retire(std::move(vr));
    Retire(std::move(audioOut));
    Retire(std::move(mic));
    {
        // Release keys this session pressed even when a replacement is about to start.
        // The handoff queue runs this Close before the new session's Start, so the
        // release cannot undo keys the new session has not injected yet.
        std::lock_guard inputLock(m_inputMutex);
        input::ReleaseAll();
    }
    if (!m_replaced.load(std::memory_order_relaxed)) {
        // R32 P1-6: only a real disconnect takes the PC back. When a replacement session already
        // owns the headset these globals would undo what its own start does.
        App::Get().Bridge().SetHeadsetConnected(false);
        audio::RestoreDefaults();
    }
    CloseHmdLogs();

    if (closedFromWorker) {
        // The detached worker still reads `this` until it leaves WorkerLoop; hold a reference
        // until its exit guard signals completion, then let the last reference go off-thread.
        std::shared_ptr<ClientSession> keepAlive = selfKeepAlive;
        if (keepAlive &&
            !RetirePool::Global().Post([keepAlive]() mutable {
                std::unique_lock lock(keepAlive->m_lifecycleMutex);
                keepAlive->m_lifecycleCv.wait_for(lock, std::chrono::milliseconds(kRetireWaitMs),
                                                  [keepAlive] { return keepAlive->m_workerDone; });
            })) {
            // No thread could be created, and this frame is the worker itself: the only way to keep
            // `this` valid for the rest of WorkerLoop is to never free the session. A leaked
            // reference on a near-out-of-memory path beats the use-after-free it would cause.
            new std::shared_ptr<ClientSession>(std::move(keepAlive));
        }
    }
}

void ClientSession::HandleDatagram(const uint8_t* data, size_t size, const rc::NetAddress& from) {
    if (m_closed) return;
    m_connection->HandleDatagram(data, size, from);
}

void ClientSession::Tick(int64_t nowNs) {
    if (m_closed) return;
    m_connection->Tick(nowNs);
    if (nowNs - m_lastStatsNs > 1'000'000'000LL) {
        m_lastStatsNs = nowNs;
        Enqueue(json{{"type", "_tick"}});
    }
}

void ClientSession::SendControl(const json& message) {
    if (m_closed) return;
    // Non-UTF-8 bytes (device/GPU/app names) must not throw type_error.316: replace them.
    m_connection->SendControl(message.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
}

ClientCaps ClientSession::Caps() {
    std::lock_guard lock(m_mutex);
    return m_caps;
}

ClientStreamSettings ClientSession::StreamSettings() {
    std::lock_guard lock(m_mutex);
    return m_settings;
}

json ClientSession::SyncedSettingsForUi() {
    // m_syncMutex keeps the store snapshot and the ownership map in step; the store
    // mutex is never taken under m_mutex (Update holds it across a settings.json write).
    std::lock_guard syncLock(m_syncMutex);
    const Settings s = SettingsStore::Get().Snapshot();
    std::lock_guard lock(m_mutex);
    json out = s.ToJson(true);
    out[rc::synced::kCodec] = s.codec;
    out[rc::synced::kTenBit] = s.tenBit;
    out[rc::synced::kAdaptiveBitrate] = s.adaptiveBitrate;
    out[rc::synced::kDesktopFps] = s.desktopFps;
    out[rc::synced::kStreamProfile] = s.streamProfile;
    for (const char* key : kSessionSyncedKeys) {
        if (m_ownedSettings.count(key)) continue;
        if (std::string(key) == rc::synced::kCodec) out[key] = m_settings.codec;
        else if (std::string(key) == rc::synced::kTenBit) out[key] = m_settings.tenBit;
        else if (std::string(key) == rc::synced::kAdaptiveBitrate) out[key] = m_settings.adaptiveBitrate;
        else if (std::string(key) == rc::synced::kDesktopFps) out[key] = m_settings.desktopFps;
        else if (std::string(key) == "gazeFoveation") out["foveatedEncoding"] = m_settings.gazeFoveation;
        else if (std::string(key) == "foveaSize") out[key] = m_settings.foveaSize;
        else if (std::string(key) == "foveaPeriphery") out[key] = m_settings.foveaPeriphery;
        else if (std::string(key) == "streamAudio") out[key] = m_settings.streamAudio;
        else if (std::string(key) == "micPassthrough") out[key] = m_settings.micPassthrough;
        else if (std::string(key) == "micNoiseSuppression") out[key] = std::clamp(m_settings.micNoiseSuppression, 0, 2);
        else if (std::string(key) == "micNoiseStrength") out[key] = std::clamp(m_settings.micNoiseStrength, rc::bounds::kMicNoiseStrengthMin, rc::bounds::kMicNoiseStrengthMax);
        else if (std::string(key) == "micVolume") out[key] = std::clamp(m_settings.micVolume, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax);
        else if (std::string(key) == "micMonitor") out[key] = m_settings.micMonitor;
    }
    return out;
}

bool ClientSession::AdoptHeadsetOwnedSettings() {
    // Ownership and persistence share m_syncMutex with PC edits, so no newer PC write
    // is overwritten; m_mutex only guards the short copies (never store I/O).
    std::lock_guard syncLock(m_syncMutex);
    ClientStreamSettings settings;
    std::map<std::string, json> owned;
    {
        std::lock_guard lock(m_mutex);
        settings = m_settings;
        owned = m_ownedSettings;
    }
    return AdoptHeadsetOwnedSettingsLocked(settings, owned);
}

// Caller holds m_syncMutex and must not hold m_mutex: the snapshot/Update below can
// block on the store mutex (held across a settings.json write by another Update).
bool ClientSession::AdoptHeadsetOwnedSettingsLocked(const ClientStreamSettings& settings,
                                                    const std::map<std::string, json>& owned) {
    const Settings pc = SettingsStore::Get().Snapshot();
    // A86 (user, 2026-11-23): the picture tier is no longer a synced choice. The PC
    // used to adopt a headset-owned streamProfile into its settings so the headset's
    // slider became the tuner's floor; both sliders are gone now, so a value a
    // headset still sends is IGNORED - never adopted. Adaptive bitrate keeps the
    // pre-A86 rule untouched.
    const bool adaptiveDiff = !owned.count(rc::synced::kAdaptiveBitrate) &&
                              pc.adaptiveBitrate != settings.adaptiveBitrate;
    const bool codecDiff = !owned.count(rc::synced::kCodec) && pc.codec != settings.codec;
    const bool tenBitDiff = !owned.count(rc::synced::kTenBit) && pc.tenBit != settings.tenBit;
    const bool desktopFpsDiff = !owned.count(rc::synced::kDesktopFps) &&
                                pc.desktopFps != settings.desktopFps;
    const bool foveatedDiff = !owned.count("gazeFoveation") &&
                              pc.foveatedEncoding != settings.gazeFoveation;
    const bool foveaSizeDiff = !owned.count("foveaSize") && pc.foveaSize != settings.foveaSize;
    const bool foveaPeripheryDiff = !owned.count("foveaPeriphery") &&
                                   pc.foveaPeriphery != settings.foveaPeriphery;
    const bool streamAudioDiff = !owned.count("streamAudio") && pc.streamAudio != settings.streamAudio;
    const bool micPassthroughDiff = !owned.count("micPassthrough") &&
                                    pc.micPassthrough != settings.micPassthrough;
    const bool micNoiseSuppressionDiff = !owned.count("micNoiseSuppression") &&
                                         std::clamp(pc.micNoiseSuppression, 0, 2) !=
                                             std::clamp(settings.micNoiseSuppression, 0, 2);
    const bool micNoiseStrengthDiff = !owned.count("micNoiseStrength") &&
                                      std::fabs(pc.micNoiseStrength - settings.micNoiseStrength) > 0.001f;
    const bool micVolumeDiff = !owned.count("micVolume") &&
                               std::fabs(pc.micVolume - settings.micVolume) > 0.001f;
    const bool micMonitorDiff = !owned.count("micMonitor") && pc.micMonitor != settings.micMonitor;
    if (!adaptiveDiff && !codecDiff && !tenBitDiff && !desktopFpsDiff && !foveatedDiff && !foveaSizeDiff &&
        !foveaPeripheryDiff && !streamAudioDiff && !micPassthroughDiff && !micNoiseSuppressionDiff &&
        !micNoiseStrengthDiff && !micVolumeDiff && !micMonitorDiff)
        return true;
    if (!SettingsStore::Get().Update([&](Settings& s) {
            if (adaptiveDiff) s.adaptiveBitrate = settings.adaptiveBitrate;
            if (codecDiff) s.codec = settings.codec;
            if (tenBitDiff) s.tenBit = settings.tenBit;
            if (desktopFpsDiff) s.desktopFps = settings.desktopFps;
            if (foveatedDiff) s.foveatedEncoding = settings.gazeFoveation;
            if (foveaSizeDiff) s.foveaSize = settings.foveaSize;
            if (foveaPeripheryDiff) s.foveaPeriphery = settings.foveaPeriphery;
            if (streamAudioDiff) s.streamAudio = settings.streamAudio;
            if (micPassthroughDiff) s.micPassthrough = settings.micPassthrough;
            if (micNoiseSuppressionDiff) s.micNoiseSuppression = std::clamp(settings.micNoiseSuppression, 0, 2);
            if (micNoiseStrengthDiff) {
                s.micNoiseStrength = std::clamp(settings.micNoiseStrength, rc::bounds::kMicNoiseStrengthMin,
                                                rc::bounds::kMicNoiseStrengthMax);
                s.micNoiseSuppression = rc::bounds::NoiseStrengthToLegacyLevel(s.micNoiseStrength);
            }
            if (micVolumeDiff)
                s.micVolume = std::clamp(settings.micVolume, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax);
            if (micMonitorDiff) s.micMonitor = settings.micMonitor;
            if (adaptiveDiff) s.syncedSettingOwners[rc::synced::kAdaptiveBitrate] = "headset";
            if (codecDiff) s.syncedSettingOwners[rc::synced::kCodec] = "headset";
            if (tenBitDiff) s.syncedSettingOwners[rc::synced::kTenBit] = "headset";
            if (desktopFpsDiff) s.syncedSettingOwners[rc::synced::kDesktopFps] = "headset";
            if (foveatedDiff) s.syncedSettingOwners["gazeFoveation"] = "headset";
            if (foveaSizeDiff) s.syncedSettingOwners["foveaSize"] = "headset";
            if (foveaPeripheryDiff) s.syncedSettingOwners["foveaPeriphery"] = "headset";
            if (micNoiseSuppressionDiff || micNoiseStrengthDiff)
                s.syncedSettingOwners["micNoiseSuppression"] = "headset";
            if (micNoiseStrengthDiff) s.syncedSettingOwners["micNoiseStrength"] = "headset";
            if (micVolumeDiff) s.syncedSettingOwners["micVolume"] = "headset";
            if (micMonitorDiff) s.syncedSettingOwners["micMonitor"] = "headset";
            if (streamAudioDiff) s.syncedSettingOwners["streamAudio"] = "headset";
            if (micPassthroughDiff) s.syncedSettingOwners["micPassthrough"] = "headset";
        }))
        return false;
    return true;
}

// ---------------------------------------------------------------------------

void ClientSession::OnControl(const std::string& text) {
    json m;
    try {
        m = json::parse(text);
    } catch (...) {
        RC_LOGW("Malformed control message");
        return;
    }
    if (!m.is_object()) return;
    // This runs on the receive thread, so every read here is one that must not throw: a control
    // message whose "type" is a number used to end the process (json_field.h).
    const std::string type = StrField(m, "type");
    if (type.empty()) return;
    // The control types that act on the desktop right here, on the receive thread, instead of going
    // through the worker queue (Enqueue drops queued messages once the session is closed).
    const bool injects = type == rc::msg::kMouseButton || type == rc::msg::kMouseWheel ||
                         type == rc::msg::kKey || type == rc::msg::kText || type == rc::msg::kPcKeyboard ||
                         type == rc::msg::kImeToggle;
    // R32 P0-2: these direct injections are the only subsystem side effect left that did not check
    // m_closed. A datagram that was already in flight when Close ran would press keys into whatever
    // window the user has taken back - Close releases the held keys before it returns. m_closed is a
    // one-way latch, so a relaxed read is the same one HandleDatagram does.
    if (injects) {
        std::lock_guard inputLock(m_inputMutex);
        if (m_closed.load(std::memory_order_acquire)) return;
        if (!m_inputAllowed) {
            NoteInputRefused(type);
            return;
        }
        if (type == rc::msg::kMouseButton) {
            input::MouseButton(IntField(m, "button", 0), BoolField(m, "down", false));
            return;
        }
        if (type == rc::msg::kMouseWheel) {
            input::MouseWheel(FloatField(m, "dx", 0.f), FloatField(m, "dy", 0.f));
            return;
        }
        if (type == rc::msg::kKey) {
            input::Key(uint16_t(std::clamp(IntField(m, "vk", 0), 0, 0xFFFF)), BoolField(m, "down", false));
            return;
        }
        if (type == rc::msg::kText) {
            input::Text(Widen(StrField(m, "text")));
            return;
        }
        if (type == rc::msg::kPcKeyboard) {
            Enqueue(std::move(m));
            return;
        }
        if (type == rc::msg::kImeToggle) {
            input::ToggleForegroundIme();
            return;
        }
    }
    if (type.front() == '_') return;
    if (m.contains("settings") && !m["settings"].is_object()) return;
    Enqueue(std::move(m));
}

void ClientSession::Enqueue(json message) {
    std::lock_guard sessionLock(m_mutex);
    EnqueueLocked(std::move(message));
}

void ClientSession::EnqueueLocked(json message) {
    std::lock_guard lock(m_queueMutex);
    if (m_closed) return;
    const auto coalesces = [](const std::string& type) {
        return type == rc::msg::kUpdateSettings || type == "_profile" || type == "_serverInfo" ||
               type == "_pushUi" || type == "_audio" || type == "_tick" || type == "_monitors";
    };
    // A92: Enqueue is also reached from the receive thread. Every message in
    // this queue has its type validated before it gets here, but reading it
    // through the throwing accessor would still be one malformed control
    // message away from std::terminate if that ever changed.
    const std::string type = StrField(message, "type");
    if (type == rc::msg::kUpdateSettings && !ValidSettingsUpdateEnvelope(message, m_pcKeyRevisions)) return;
    if (coalesces(type)) {
        for (auto it = m_queue.rbegin(); it != m_queue.rend(); ++it) {
            const std::string queuedType = StrField(*it, "type");
            if (!coalesces(queuedType)) break;
            if (queuedType != type) continue;
            if (type == rc::msg::kUpdateSettings) {
                uint64_t incomingRevision = 0, queuedRevision = 0;
                bool incomingPresent = false, queuedPresent = false;
                if (!ReadSettingsUpdateRevision(message, incomingRevision, incomingPresent)) return;
                const bool queuedValid = ReadSettingsUpdateRevision(*it, queuedRevision, queuedPresent);
                const bool incomingSnapshot = HasSettingsSnapshot(message);
                const bool queuedSnapshot = HasSettingsSnapshot(*it);
                if (incomingSnapshot) {
                    if (!queuedSnapshot) {
                        if (queuedValid && queuedPresent && (!incomingPresent || incomingRevision <= queuedRevision))
                            return;
                        *it = std::move(message);
                        return;
                    }
                    if (queuedValid && queuedPresent) {
                        if (!incomingPresent || incomingRevision <= queuedRevision) return;
                        *it = std::move(message);
                        return;
                    }
                    if (queuedValid && incomingPresent) {
                        *it = std::move(message);
                        return;
                    }
                } else if (!queuedSnapshot && !queuedPresent && incomingPresent) {
                    (*it)["settingsUpdateRevision"] = incomingRevision;
                }
                // Legacy endpoints have no snapshot sequence. A value and its ACK are one
                // decision: an ACK-only update retires the older queued value for that key.
                json& queued = (*it)["settings"];
                if (!queued.is_object()) {
                    if (incomingSnapshot || queuedSnapshot) break;
                    queued = json::object();
                }
                const json& incoming = ObjectField(message, "settings");
                const auto effectiveRevisions = [](const json& envelope) -> const json* {
                    if (const auto revisions = envelope.find("ackPcRevisions"); revisions != envelope.end())
                        return &*revisions;
                    if (const auto revisions = envelope.find("_pcRevisions"); revisions != envelope.end())
                        return &*revisions;
                    return nullptr;
                };
                const auto revisionFor = [&](const json& envelope, const std::string& key) {
                    const json* revisions = effectiveRevisions(envelope);
                    if (!revisions) return uint64_t{0};
                    const auto rev = revisions->find(key);
                    return rev == revisions->end() ? uint64_t{0} : rev->get<uint64_t>();
                };
                const json* queuedRevisions = effectiveRevisions(*it);
                json mergedRevisions = queuedRevisions ? *queuedRevisions : json::object();
                (*it).erase("_pcRevisions");
                (*it)["ackPcRevisions"] = std::move(mergedRevisions);
                json& merged = (*it)["ackPcRevisions"];
                for (auto value = incoming.begin(); value != incoming.end(); ++value) {
                    const bool synced = std::find(std::begin(kSessionSyncedKeys), std::end(kSessionSyncedKeys),
                                                  value.key()) != std::end(kSessionSyncedKeys);
                    if (synced && revisionFor(message, value.key()) < revisionFor(*it, value.key())) continue;
                    queued[value.key()] = value.value();
                }
                if (const json* incomingRevisions = effectiveRevisions(message)) {
                    const bool preserveQueuedValues = (incomingPresent || queuedPresent) && !incomingSnapshot;
                    for (auto rev = incomingRevisions->begin(); rev != incomingRevisions->end(); ++rev) {
                        const auto previous = merged.find(rev.key());
                        const uint64_t queuedRevision = previous == merged.end() ? 0 : previous->get<uint64_t>();
                        const uint64_t incomingRevision = rev->get<uint64_t>();
                        if (incomingRevision < queuedRevision) continue;
                        merged[rev.key()] = rev.value();
                        if (incomingRevision > queuedRevision && !incoming.contains(rev.key()) && !preserveQueuedValues)
                            queued.erase(rev.key());
                    }
                }
            }
            return;
        }
    }
    constexpr size_t kMaxQueueSize = 256;
    if (m_queue.size() >= kMaxQueueSize && (type.empty() || type.front() != '_') &&
        type != rc::msg::kClientInfo && type != rc::msg::kUpdateSettings &&
        type != rc::msg::kStartVr && type != rc::msg::kStopVr &&
        type != rc::msg::kStartDesktop && type != rc::msg::kStopDesktop &&
        type != rc::msg::kLaunchSteamVr && type != rc::msg::kStopSteamVr &&
        type != rc::msg::kLaunchGame && type != rc::msg::kPcKeyboard) {
        return;
    }
    m_queue.push_back(std::move(message));
    m_queueCv.notify_one();
}

void ClientSession::ScheduleVideoRestart(bool vr, bool desktop) {
    if (!vr && !desktop) return;
    std::lock_guard lock(m_queueMutex);
    m_restartVr |= vr;
    m_restartDesktop |= desktop;
    const int64_t now = rc::NowNs();
    m_restartDueNs = std::max(now + 200'000'000LL, m_lastSettingsRestartNs + 3'000'000'000LL);
    m_queueCv.notify_one();
}

void ClientSession::OnPacket(rc::PacketType type, const uint8_t* payload, size_t size) {
    switch (type) {
        case rc::PacketType::Tracking: {
            if (size < sizeof(rc::TrackingPayload)) return;
            rc::TrackingPayload t;
            std::memcpy(&t, payload, sizeof(t));
            rcvr::TrackingSnapshot s{};
            static std::atomic<uint64_t> seq{0};
            s.sequence = ++seq;
            s.receivedPcNs = rc::NowNs();
            s.headsetTargetNs = t.targetDisplayTimeNs;
            const bool clockValid = m_connection->HasClockOffset();
            s.targetDisplayPcNs = clockValid
                                      ? m_connection->RemoteToLocalNs(int64_t(t.targetDisplayTimeNs))
                                      : s.receivedPcNs + 40'000'000;
            s.flags = t.flags;
            std::memcpy(s.hmd.orientation, t.hmd.orientation, sizeof(float) * 4);
            std::memcpy(s.hmd.position, t.hmd.position, sizeof(float) * 3);
            std::memcpy(s.hmd.linearVelocity, t.hmdLinearVelocity, sizeof(float) * 3);
            std::memcpy(s.hmd.angularVelocity, t.hmdAngularVelocity, sizeof(float) * 3);
            for (int h = 0; h < 2; h++) {
                const auto& c = t.controllers[h];
                auto& d = s.controllers[h];
                d.flags = c.flags;
                d.buttons = c.buttons;
                d.trigger = c.trigger;
                d.grip = c.grip;
                d.thumbstick[0] = c.thumbstick[0];
                d.thumbstick[1] = c.thumbstick[1];
                std::memcpy(d.pose.orientation, c.pose.orientation, sizeof(float) * 4);
                std::memcpy(d.pose.position, c.pose.position, sizeof(float) * 3);
                std::memcpy(d.pose.linearVelocity, c.linearVelocity, sizeof(float) * 3);
                std::memcpy(d.pose.angularVelocity, c.angularVelocity, sizeof(float) * 3);
            }
            App::Get().Bridge().PublishTracking(s, clockValid);
            MeasurePoseWait(s.receivedPcNs);
            // Where the eyes look comes after the poses, from headsets doing foveated encoding.
            if (size >= sizeof(t) + sizeof(rc::GazePayload)) {
                const bool externalFresh =
                    (s.receivedPcNs - m_lastExternalGazeNs.load(std::memory_order_relaxed)) < 500'000'000LL;
                if (!externalFresh) {
                    rc::GazePayload g;
                    std::memcpy(&g, payload + sizeof(t), sizeof(g));
                    std::lock_guard lock(m_mutex);
                    if (m_vr) m_vr->SetGaze(g);
                }
            }
            break;
        }
        case rc::PacketType::BodyTracking: {
            if (size < sizeof(rc::BodyTrackingPayload)) return;
            static_assert(rc::kBodyTrackerCount == rcvr::kBodyTrackers);
            rc::BodyTrackingPayload b;
            std::memcpy(&b, payload, sizeof(b));
            rcvr::BodySnapshot s{};
            s.receivedPcNs = rc::NowNs();
            s.validMask = b.validMask;
            for (int i = 0; i < rc::kBodyTrackerCount; i++) {
                std::memcpy(s.poses[i].orientation, b.poses[i].orientation, sizeof(float) * 4);
                std::memcpy(s.poses[i].position, b.poses[i].position, sizeof(float) * 3);
            }
            App::Get().Bridge().PublishBody(s);
            break;
        }
        case rc::PacketType::FaceTracking: {
            if (size < sizeof(rc::FaceTrackingPayload)) return;
            rc::FaceTrackingPayload f;
            std::memcpy(&f, payload, sizeof(f));
            FaceShare::Get().Publish(f);
            break;
        }
        case rc::PacketType::HandSkeleton: {
            if (size < sizeof(rc::HandSkeletonPayload)) return;
            static_assert(rc::kHandBoneCount == rcvr::kHandBones);
            rc::HandSkeletonPayload h;
            std::memcpy(&h, payload, sizeof(h));
            if (h.hand > 1) return;
            rcvr::HandSnapshot s{};
            s.receivedPcNs = rc::NowNs();
            for (int i = 0; i < rc::kHandBoneCount; i++) {
                std::memcpy(s.bones[i].orientation, h.bones[i].orientation, sizeof(float) * 4);
                std::memcpy(s.bones[i].position, h.bones[i].position, sizeof(float) * 3);
            }
            App::Get().Bridge().PublishHand(h.hand, s);
            break;
        }
        case rc::PacketType::Pointer: {
            if (size < sizeof(rc::PointerPayload)) return;
            rc::PointerPayload p;
            std::memcpy(&p, payload, sizeof(p));
            if (!p.visible) return;
            std::lock_guard lock(m_mutex);
            auto it = m_desktop.find(p.monitorStreamId);
            if (it != m_desktop.end()) {
                if (m_inputAllowed) input::MoveMouse(it->second->Monitor(), p.u, p.v);
                if (m_lastMouseMonitor != p.monitorStreamId) {
                    m_lastMouseMonitor = p.monitorStreamId;
                    for (auto& [id, s] : m_desktop) s->SetActive(true);
                }
            }
            break;
        }
        case rc::PacketType::Audio: {
            if (size < sizeof(rc::AudioPacketHeader)) return;
            const auto stream = rc::AudioStream(payload[0]);
            if (stream != rc::AudioStream::MicToPc && stream != rc::AudioStream::MicToPcRedundancy) return;
            std::lock_guard lock(m_mutex);
            if (m_mic) {
                if (stream == rc::AudioStream::MicToPc) {
                    m_mic->PushPacket(payload, size);
                } else {
                    m_mic->PushRedundancy(payload, size);
                }
            }
            break;
        }
        case rc::PacketType::VideoFeedback: {
            if (size < rc::kVideoFeedbackMinSize) return;
            rc::VideoFeedbackPayload fb{};
            fb.queueDelayMs = -1;  // stays so when an older headset doesn't send it
            std::memcpy(&fb, payload, std::min(size, sizeof(fb)));
            std::lock_guard lock(m_mutex);
            if (fb.streamId == rc::kVrStreamId) {
                if (m_vr && !m_vr->Paused()) m_vr->OnFeedback(fb);
            } else if (auto it = m_desktop.find(fb.streamId); it != m_desktop.end()) {
                it->second->OnFeedback(fb);
            }
            break;
        }
        default:
            break;
    }
}

void ClientSession::WorkerLoop() {
    struct WorkerDoneGuard {
        ClientSession* self;
        // R32 P1-7: the worker's own reference to the session, handed over by Start of this frame and
        // released by the guard below, never by this stack. Without it the last shared_ptr could be
        // dropped while this thread is still inside HandleMessage, and ~ClientSession would then run
        // either here (a member function freeing its own object) or under a Close that is still
        // waiting for m_workerDone.
        std::shared_ptr<ClientSession> keepAlive;
        ~WorkerDoneGuard() {
            {
                std::lock_guard lock(self->m_lifecycleMutex);
                self->m_workerDone = true;
            }
            self->m_lifecycleCv.notify_all();
            if (!keepAlive) return;
            // Dropping the last reference here would free the session while its own thread is still
            // returning through this frame, so the release goes to the retire pool. A pool that
            // cannot spawn a thread gets the reference leaked instead - the same trade Close makes.
            auto* held = new std::shared_ptr<ClientSession>(std::move(keepAlive));
            if (!RetirePool::Global().Post([held] { delete held; })) {
                RC_LOGW("Session worker exit: no retire thread could start, the session reference is kept");
            }
        }
    } workerDoneGuard{this, weak_from_this().lock()};
    ScopedCoInit com;
    // Greet: announce what this PC can do.
    SendServerInfo();
    SendMonitors();
    while (!m_closed) {
        json m;
        {
            std::unique_lock lock(m_queueMutex);
            while (!m_closed && m_queue.empty()) {
                if (!m_restartDueNs) {
                    m_queueCv.wait(lock);
                } else {
                    const int64_t remaining = m_restartDueNs - rc::NowNs();
                    if (remaining <= 0) break;
                    m_queueCv.wait_for(lock, std::chrono::nanoseconds(remaining));
                }
            }
            if (m_closed) break;
            if (!m_queue.empty()) {
                m = std::move(m_queue.front());
                m_queue.pop_front();
            } else {
                m = {{"type", "_rebuild"}, {"vr", m_restartVr}, {"desktop", m_restartDesktop}};
                m_restartVr = m_restartDesktop = false;
                m_restartDueNs = 0;
                m_lastSettingsRestartNs = rc::NowNs();
            }
        }
        try {
            HandleMessage(m);
        } catch (const std::exception& e) {
            RC_LOGW("Error handling %s: %s", StrFieldOr(m, "type", "?").c_str(), e.what());
        } catch (...) {
            // R32 P2-10: an unknown throw (a json type_error, an allocation failure) used to escape the
            // thread body, and std::thread runs its thunk under a no-throw barrier: the whole streamer
            // dies by std::terminate instead of the session. The type key is protocol state, never
            // payload text.
            RC_LOGW("Error handling %s: unknown exception", StrFieldOr(m, "type", "?").c_str());
        }
    }
}

void ClientSession::HandleMessage(const json& m) {
    const std::string type = StrField(m, "type");  // A92: queued messages crossed the receive thread
    if (type == "_tick") {
        // Steam VR launch timeout.
        bool launchTimedOut = false;
        bool resyncRunning = false;
        std::string curProducer, curApp;
        {
            std::lock_guard lock(m_mutex);
            if (m_steamVrLaunchNs) {
                // The stream really running means the launch worked, whatever the state says
                // (a "launching" that landed after the stream's own "running" is the stale one).
                if (m_vr && m_vr->Running()) {
                    m_steamVrLaunchNs = 0;
                    if (m_vrState == "launching") {
                        m_vrState = "running";
                        curProducer = m_vrProducer;
                        curApp = m_vrApp;
                        resyncRunning = true;
                    }
                } else if (rc::NowNs() - m_steamVrLaunchNs > 90'000'000'000LL) {
                    m_steamVrLaunchNs = 0;
                    launchTimedOut = true;
                }
            }
        }
        if (resyncRunning) {
            RC_LOGI("VR state resync on tick: launching -> running (producer=%s)", curProducer.c_str());
            SendControl({{"type", rc::msg::kVrState}, {"state", "running"}, {"producer", curProducer}, {"app", curApp}});
            App::Get().OnVrStateChanged("running", curProducer, curApp);
        }
        if (launchTimedOut) {
            NotifyVrState("error", "steamvr", "", "SteamVR did not start. Check SteamVR on your PC.", "notice.steamVrDidNotStart");
        }
        FollowSteamVrResolution();
        // A80-M1: the announced / fov-tan / rendered aspects on this same 1 s tick.
        // Purely a reading; it decides nothing and changes nothing.
        bool vrStreamLive = false;
        {
            std::lock_guard lock(m_mutex);
            vrStreamLive = m_vr != nullptr;
        }
        if (vrStreamLive) LogVrShapeReadings();
        // Server statistics for the headset's performance overlay.
        json stats{{"type", rc::msg::kServerStats}};
        {
            std::lock_guard lock(m_mutex);
            if (m_vr) {
                auto s = m_vr->Stats();
                // Stats() no longer clears the sender's counter, so report what was lost
                // since the previous report here.
                const uint32_t framesLostDelta =
                    s.framesLost >= m_lastFramesLostSent ? s.framesLost - m_lastFramesLostSent : s.framesLost;
                m_lastFramesLostSent = s.framesLost;
                stats["vr"] = {{"fps", s.fps}, {"encodeMs", s.encodeMs}, {"mbps", s.mbps},
                               {"bitrateKbps", s.bitrateKbps}, {"framesLost", framesLostDelta},
                               {"qp", s.qp}, {"encWidth", s.encWidth}, {"encHeight", s.encHeight},
                               {"gameFps", s.gameFps}, {"encFps", s.encFps}, {"droppedFps", s.droppedFps}};
                // A19 audit #2: the headset is on the desktop / in a menu, the encoder
                // is paused and these numbers freeze. The additive key marks them; the
                // cadence and the fields are unchanged (old headsets ignore the key).
                if (m_vr->Paused()) stats["vr"]["paused"] = true;
            }
            json desk = json::array();
            for (auto& [id, d] : m_desktop) {
                auto s = d->Stats();
                desk.push_back({{"streamId", id}, {"fps", s.fps}, {"encodeMs", s.encodeMs}, {"mbps", s.mbps},
                                {"bitrateKbps", s.bitrateKbps}});
            }
            stats["desktop"] = desk;
        }
        stats["rttMs"] = m_connection->Stats().rttMs;
        SendControl(stats);
        return;
    }
    if (type == "_monitors") return SendMonitors();
    if (type == "_audio") return UpdateAudio();
    if (type == "_profile") return ScheduleVideoRestart(true, true);
    if (type == "_rebuild") return RestartVideoForProfile(m.value("vr", false), m.value("desktop", false));
    // A VR-only restart: the decode-scale ladder never touches desktop streams.
    if (type == "_vrRebuild") return ScheduleVideoRestart(true, false);
    if (type == "_serverInfo") return SendServerInfo();
    if (type == "_pushUi") {
        App::Get().PushUi(App::Get().StateJson());
        return;
    }
    if (type == rc::msg::kClientInfo) {
        if (!ApplyClientInfo(m)) return;
        {
            const ClientStreamSettings hs = StreamSettings();
            RC_LOGI("Headset initial settings: codec=%s tenBit=%d frameGen=%d scale=%.2f matchSteamVr=%d "
                    "foveation=%d(size=%.2f periph=%.2f tracked=%d) hz=%.0f vrMbps=%d abr=%d audio=%d mic=%d "
                    "debugScale=%d",
                    hs.codec.c_str(), int(hs.tenBit), int(hs.frameGeneration), hs.vrScale, int(hs.matchSteamVr),
                    int(hs.gazeFoveation), hs.foveaSize, hs.foveaPeriphery, int(hs.eyesTracked), hs.refreshRate,
                    hs.vrBitrateMbps, int(hs.adaptiveBitrate), int(hs.streamAudio), int(hs.micPassthrough),
                    hs.debugEncodeScalePct);
            // The sound settings in full, once per session: what the microphone and noise
            // lines that follow are measured against.
            RC_LOGI("Headset sound settings: PC sound to the headset=%d, headset microphone to this PC=%d, "
                    "microphone volume=%.2f, sidetone=%d, noise suppression=%d at %.2f (the speaker volume is the "
                    "headset's own)",
                    int(hs.streamAudio), int(hs.micPassthrough), hs.micVolume, int(hs.micMonitor),
                    hs.micNoiseSuppression, hs.micNoiseStrength);
        }
        LogAutoCapability();
        SendServerInfo();
        SendMonitors();
        StartVr();
        UpdateAudio();
        return;
    }
    if (type == rc::msg::kUpdateSettings) {
        ClientStreamSettings before = StreamSettings();
        if (!ApplyClientInfo(m)) return;
        ClientStreamSettings after = StreamSettings();
        {
            auto logBool = [](const char* k, bool a, bool b) {
                if (a != b) RC_LOGI("Headset setting changed: %s = %s -> %s", k, a ? "true" : "false", b ? "true" : "false");
            };
            auto logInt = [](const char* k, int a, int b) {
                if (a != b) RC_LOGI("Headset setting changed: %s = %d -> %d", k, a, b);
            };
            auto logFloat = [](const char* k, float a, float b) {
                if (std::fabs(a - b) > 0.001f) RC_LOGI("Headset setting changed: %s = %.3f -> %.3f", k, a, b);
            };
            if (before.codec != after.codec)
                RC_LOGI("Headset setting changed: codec = %s -> %s", before.codec.c_str(), after.codec.c_str());
            logBool("tenBit", before.tenBit, after.tenBit);
            logBool("frameGeneration", before.frameGeneration, after.frameGeneration);
            if (before.vrQuality != after.vrQuality)
                RC_LOGI("Headset setting changed: vrQuality = %s -> %s", before.vrQuality.c_str(), after.vrQuality.c_str());
            logFloat("vrScale", before.vrScale, after.vrScale);
            logBool("matchSteamVr", before.matchSteamVr, after.matchSteamVr);
            logBool("gazeFoveation", before.gazeFoveation, after.gazeFoveation);
            logFloat("foveaSize", before.foveaSize, after.foveaSize);
            logFloat("foveaPeriphery", before.foveaPeriphery, after.foveaPeriphery);
            logInt("debugEncodeScalePct", before.debugEncodeScalePct, after.debugEncodeScalePct);
            logBool("eyesTracked", before.eyesTracked, after.eyesTracked);
            logInt("vrBitrateMbps", before.vrBitrateMbps, after.vrBitrateMbps);
            logInt("desktopBitrateMbps", before.desktopBitrateMbps, after.desktopBitrateMbps);
            logInt("desktopFps", before.desktopFps, after.desktopFps);
            logBool("adaptiveBitrate", before.adaptiveBitrate, after.adaptiveBitrate);
            logBool("streamAudio", before.streamAudio, after.streamAudio);
            logBool("micPassthrough", before.micPassthrough, after.micPassthrough);
            logFloat("micVolume", before.micVolume, after.micVolume);
            logBool("micMonitor", before.micMonitor, after.micMonitor);
            logInt("micNoiseSuppression", before.micNoiseSuppression, after.micNoiseSuppression);
            logFloat("micNoiseStrength", before.micNoiseStrength, after.micNoiseStrength);
        }
        // A82-M3: the PC-visible half of the headset's rate chase. FollowDisplayRate
        // (headset/app/src/main/cpp/app/app.cpp:292-309) pushes the panel's ACTUAL rate
        // through settings.refreshRate after 6 s of divergence; KeepRefreshRate's 2 s retry
        // loop (xr_context.cpp:762-780) never reaches the wire. Readings only.
        // A94: the decision rides the EFFECTIVE rate. On a device that enumerates only
        // [72] while its panel idles at 90, the chase alternated 72 <-> 90 and every flip
        // rebuilt a stream that was already going to run at 72 Hz - 4 rebuilds in 11 min
        // in the 2026-11-24 01:05 PICO 4 log, two of them 7 s apart. Storing the raw
        // request is untouched: a device that lists both rates still rebuilds on a real move.
        const ClientCaps capsSnap = Caps();
        const float hzBefore = EffectiveRefreshRate(before.refreshRate, capsSnap.refreshRates);
        const float hzAfter = EffectiveRefreshRate(after.refreshRate, capsSnap.refreshRates);
        if (hzBefore != hzAfter)
            RC_LOGI("Headset moved refreshRate %.0f -> %.0f Hz (its panel's actual rate) - the stream rebuilds at it",
                    before.refreshRate, after.refreshRate);
        else if (before.refreshRate != after.refreshRate)
            RC_LOGI("Headset moved refreshRate %.0f -> %.0f Hz but both map to the %.0f Hz the stream already "
                    "runs at (device list [%s]) - no rebuild",
                    before.refreshRate, after.refreshRate, hzAfter, A82RateList(capsSnap.refreshRates).c_str());
        // A86: the headset slider and its floor are gone. Legacy clients still send
        // streamProfile, but it is not adopted and cannot restart a stream.
        const bool videoChanged = before.codec != after.codec || before.tenBit != after.tenBit ||
                                  before.vrQuality != after.vrQuality || before.vrScale != after.vrScale ||
                                  before.matchSteamVr != after.matchSteamVr || before.gazeFoveation != after.gazeFoveation ||
                                  std::fabs(before.foveaSize - after.foveaSize) > 0.001f ||
                                  std::fabs(before.foveaPeriphery - after.foveaPeriphery) > 0.001f ||
                                  before.eyesTracked != after.eyesTracked ||
                                  before.frameGeneration != after.frameGeneration ||
                                  hzBefore != hzAfter /* A94: effective, not the raw chase value */ ||
                                  before.debugEncodeScalePct != after.debugEncodeScalePct ||
                                  before.vrBitrateMbps != after.vrBitrateMbps ||
                                  before.adaptiveBitrate != after.adaptiveBitrate;
        const bool desktopChanged = before.codec != after.codec || before.tenBit != after.tenBit ||
                                    before.desktopFps != after.desktopFps ||
                                    before.desktopBitrateMbps != after.desktopBitrateMbps ||
                                    before.adaptiveBitrate != after.adaptiveBitrate;
        ScheduleVideoRestart(videoChanged, desktopChanged);
        if (before.streamAudio != after.streamAudio || before.micPassthrough != after.micPassthrough)
            Enqueue(json{{"type", "_audio"}});
        const bool syncedChanged = before.codec != after.codec || before.tenBit != after.tenBit ||
                                   before.adaptiveBitrate != after.adaptiveBitrate ||
                                   before.desktopFps != after.desktopFps;
        // §7 根因 2: the PC UI must refresh on ANY headset change the UI displays
        // (fovea params, gaze foveation, VR bitrate, audio routing) - not just the four
        // synced keys. before/after already cover exactly those fields.
        const bool uiVisibleChanged = syncedChanged ||
                                      before.foveaSize != after.foveaSize ||
                                      std::fabs(before.foveaPeriphery - after.foveaPeriphery) > 0.001f ||
                                      before.gazeFoveation != after.gazeFoveation ||
                                      before.vrBitrateMbps != after.vrBitrateMbps ||
                                      before.streamAudio != after.streamAudio ||
                                      before.micPassthrough != after.micPassthrough ||
                                      std::fabs(before.micVolume - after.micVolume) > 0.001f ||
                                      std::fabs(before.micNoiseStrength - after.micNoiseStrength) > 0.001f ||
                                      before.micNoiseSuppression != after.micNoiseSuppression ||
                                      before.micMonitor != after.micMonitor;
        if (uiVisibleChanged) App::Get().PushUi(App::Get().StateJson());
        return;
    }
    if (type == rc::msg::kHmdLog) return HandleHmdLog(m);
    if (type == rc::msg::kStartDesktop) return StartDesktop(m);
    if (type == rc::msg::kStopDesktop) return StopDesktop();
    if (type == "desktop.active") {
        const std::string active = StrField(m, "monitorId");
        std::lock_guard lock(m_mutex);
        for (auto& [id, d] : m_desktop) d->SetActive(active.empty() || d->Monitor().id == active);
        return;
    }
    if (type == "desktop.keyframe") {
        std::lock_guard lock(m_mutex);
        for (auto& [id, d] : m_desktop) d->RequestKeyframe();
        if (m_vr) m_vr->RequestKeyframe();
        return;
    }
    if (type == rc::msg::kLaunchSteamVr) return LaunchSteamVr();
    if (type == rc::msg::kStopSteamVr) {
        // Close SteamVR itself. The VR stream is torn down first so no thread is still reading
        // the bridge's shared memory while the driver goes away; steamvr::Shutdown() then kills
        // the SteamVR processes. The forced-driver note is restored by the watcher thread.
        StopVr();
        // R32 P0-3: StopVr joins the VR threads in the retire pool now, so the invariant above needs an
        // explicit wait. Bounded: kRetireWaitMs (5000 ms, see net/teardown_queue.h) is past the worst
        // measured device-loss teardown, and beyond it the old code would only have hung here - the
        // runtime would never have been closed at all.
        if (!RetirePool::Global().WaitIdle(kRetireWaitMs))
            RC_LOGW("SteamVR close: a stream thread is still running after %d ms, the runtime is closed anyway",
                    kRetireWaitMs);
        steamvr::Shutdown();
        {
            std::lock_guard lock(m_mutex);
            m_steamVrLaunchNs = 0;
        }
        NotifyVrState("waiting", "steamvr", "");
        RC_LOGI("SteamVR closed at the headset's request");
        return;
    }
    if (type == "vr.restartSteamVR") {
        StopVr();
        steamvr::Restart();
        StartVr();
        if (m_closed.load(std::memory_order_acquire)) return;
        // StartVr already reported a display-setup failure. Replacing that with
        // "launching" would hide the error and arm a 90 s timeout for a stream that
        // was never built.
        if (!VrOf()) return;
        {
            std::lock_guard lock(m_mutex);
            m_steamVrLaunchNs = rc::NowNs();
        }
        NotifyVrState("launching", "steamvr", "");
        return;
    }
    if (type == rc::msg::kStartVr) return StartVr();
    if (type == rc::msg::kStopVr) {
        // The headset left the VR view. The game keeps running, so don't end the stream.
        // R32 P0-1: a copy under m_mutex - the worker holds no lock here and Close can swap the slot
        // out at any instant.
        if (auto stream = VrOf()) stream->SetPaused(true);
        return;
    }
    if (type == rc::msg::kRecenter) {
        App::Get().Bridge().Recenter();
        return;
    }
    if (type == rc::msg::kPcKeyboard) {
        if (m_inputAllowed) input::TogglePcKeyboard();
        return;
    }
    if (type == rc::msg::kVrPhase) {
        // A92: these come from the headset's control channel. A wrong-typed
        // "slipNs" used to throw on the worker thread and terminate the process.
        if (const int64_t slip = Int64Field(m, "slipNs", 0); slip > 0) App::Get().Bridge().SlipVsync(slip);
        else App::Get().Bridge().ShiftVsync(Int64Field(m, "shiftNs", 0));
        return;
    }
    if (type == rc::msg::kListGames) {
        auto games = App::Get().Games().Scan();
        json list = json::array();
        for (const auto& g : games)
            list.push_back({{"id", g.id}, {"name", g.name}, {"source", g.source}, {"hasImage", !g.image.empty()},
                            {"lastPlayed", g.lastPlayed}});
        SendControl({{"type", rc::msg::kGames}, {"games", list}});
        return;
    }
    if (type == "games.image") {
        const std::string id = StrField(m, "id");  // A92: headset control message
        auto bytes = App::Get().Games().Image(id);
        if (bytes.size() > 400 * 1024) bytes.clear();  // keep the control channel snappy
        SendControl({{"type", "games.image"}, {"id", id}, {"data", Base64Encode(bytes.data(), bytes.size())}});
        return;
    }
    if (type == rc::msg::kLaunchGame) {
        const std::string id = StrField(m, "id");  // A92: headset control message
        const bool ok = App::Get().Games().Launch(id);
        SendControl({{"type", rc::msg::kNotice}, {"level", ok ? "info" : "error"},
                     {"key", ok ? "notice.launchingGame" : "notice.couldNotLaunchGame"},
                     {"text", ok ? "Launching game…" : "Could not launch the game"}});
        if (ok) {
            // Resume a stream the headset paused on the desktop, or build one if hello
            // never got that far. A paused stream still reports Running(), so skipping
            // StartVr here left the game launch with no VR video until a later kStartVr.
            StartVr();
            if (m_closed.load(std::memory_order_acquire) || !VrOf()) return;
            auto stream = VrOf();
            if (!(stream && stream->Running())) {
                bool arm = true;
                {
                    std::lock_guard lock(m_mutex);
                    // Re-check the live stream state under m_mutex: a stale m_vrState == "running"
                    // (StopVr does not reset it) must not skip arming the launch timeout.
                    if (m_vr && m_vr->Running()) arm = false;
                    else m_steamVrLaunchNs = rc::NowNs();
                }
                if (arm) NotifyVrState("launching", "steamvr", "");  // see LaunchSteamVr
            }
        }
        return;
    }
    if (type == rc::msg::kStats) {
        // Snapshot before m_mutex: SettingsStore shares its mutex between Snapshot
        // and the file-writing Update; m_mutex must never wait on that disk I/O
        // (the UDP receive thread locks it for every pose/audio packet).
        const Settings pcAuto = SettingsStore::Get().Snapshot();
        std::unique_lock lock(m_mutex);
        m_clientStats = ObjectField(m, "stats");
        // ROUND19 T3: the decode-side autoscale ladder (default off). The headset's
        // decode average arrives here at ~1 Hz - the natural tick. A missing decodeMs
        // reads as no pressure (the ladder is conservative on absent signals), the
        // PC's own dropped-frame average and the handshake's decode-fps hint fill the
        // rest in. A step rebuilds the VR stream on the existing hot path, at most
        // once per cooldown - never the rebuild storm of 513f150. PLAN-AUTO-TUNE:
        // autoTune drives the same ladder while the user has not locked a manual
        // scale (encodeScalePct > 0 keeps it off - DECISION-TABLE §3.1).
        // A89: the old autoTune half of this gate was always true (no key, no UI
        // switch), so only the user's explicit encode-scale choice can hold the
        // ladder back now.
        const bool vrLive = m_vr && m_vr->Running() && !m_vr->Paused();
        // BuildVrStreamConfig pins encodeScale to 1.0 while foveation is on, so the ladder
        // would only pay for a full VR rebuild to get the same resolution: gate it off.
        const bool vrFoveated = m_vr && m_vr->Config().foveatedEyeWidth > 0 && m_vr->Config().foveatedEyeHeight > 0;
        if (vrLive && !vrFoveated && (pcAuto.l7Autoscale || pcAuto.encodeScalePct == 0)) {
            rc::L7Autoscale::Config c;
            const double nominalFps = m_vr ? double(m_vr->Config().fps) : 0.0;
            c.decodeBudgetMs = rc::EffectiveDecodeBudgetMs(m_caps.maxFpsAtMaxRes, nominalFps);
            m_autoscale.Configure(c);
            const double decodeMs = NumberField(m_clientStats, "decodeMs", -1.0);
            const double dropped = m_vr ? double(m_vr->Stats().droppedFps) : -1.0;
            const auto r = m_autoscale.Update(decodeMs, dropped, rc::NowNs());
            if (r.changed)
                RC_LOGI("L7 autoscale: encode scale -> %d%% (decode %.1f ms vs budget %.1f ms, dropped %.1f fps)",
                        m_autoscale.Pct(), decodeMs, c.decodeBudgetMs, dropped);
            if (r.changed) {
                m_autoTune.NoteLadderStep(rc::NowNs());  // one variable per cooldown window
                EnqueueLocked(json{{"type", "_vrRebuild"}});
            }
        }
        // PLAN-AUTO-TUNE / A84b §1: the decision layer, called on every stats tick
        // whatever the switch says. The `if (pcAuto.autoTune)` that used to sit here
        // was a second place deriving the enable decision from the settings, and a
        // gate living in a call site no test binary links can never be covered;
        // RunAutoTune now feeds Settings::autoTune into rc::AutoTune (Config::enabled)
        // and the layer decides. The ladder gate above is a different question
        // (which scale is allowed to step - DECISION-TABLE §3.1), not this one.
        RunAutoTune(lock, pcAuto);
        return;
    }
}

void ClientSession::CloseHmdLogs() {
    std::lock_guard lock(m_hmdLogsMutex);
    for (auto& [run, sink] : m_hmdLogs) {
        if (sink.file.is_open()) {
            sink.file.flush();
            sink.file.close();
        }
    }
    m_hmdLogs.clear();
}

// Receives chunks of a headset run's log (rc::msg::kHmdLog) and appends them to
// logs/hmd-<pk>-<run>.log next to streamer.log - evidence without adb. The control
// channel is reliable and ordered, so chunks are appended in send order.
void ClientSession::HandleHmdLog(const json& m) {
    if (!SettingsStore::Get().Snapshot().recordLogs) {
        CloseHmdLogs();
        return;
    }
    std::string run = StrField(m, "run");
    // The run id becomes part of a file name; keep it to a safe alphabet.
    if (!rc::SanitizeHmdLogRunId(run)) return;
    constexpr size_t kMaxHmdLogBytes = 16u * 1024u * 1024u;
    constexpr size_t kMaxHmdLogRuns = 8u;
    std::lock_guard lock(m_hmdLogsMutex);
    if (m_hmdLogs.find(run) == m_hmdLogs.end() && m_hmdLogs.size() >= kMaxHmdLogRuns) {
        RC_LOGW("Headset log run limit (%zu) reached; ignoring run %s", kMaxHmdLogRuns, run.c_str());
        return;
    }
    HmdLogSink& sink = m_hmdLogs[run];
    if (sink.done) return;
    const std::string text = StrField(m, "text");
    if (text.size() > kMaxHmdLogBytes || sink.bytes > kMaxHmdLogBytes - text.size()) {
        if (!sink.warned) {
            sink.warned = true;
            sink.done = true;
            if (sink.file.is_open()) sink.file.close();
            RC_LOGW("Headset log run %s exceeded %zu MB; ignoring the rest", run.c_str(),
                    kMaxHmdLogBytes / (1024 * 1024));
        }
        return;
    }
    const std::string name =
        "hmd-" + m_clientPk.substr(0, std::min<size_t>(8, m_clientPk.size())) + "-" + run + ".log";
    if (!sink.file.is_open()) {
        std::error_code ec;
        std::filesystem::create_directories(DataDir() / L"logs", ec);
        sink.file.open(DataDir() / L"logs" / name, std::ios::out | std::ios::app | std::ios::binary);
        if (!sink.file.is_open()) {
            RC_LOGW("Could not open %s for the headset log", name.c_str());
            sink.done = true;
            return;
        }
    }
    if (!text.empty()) {
        sink.file << text;
        sink.bytes += text.size();
        sink.file.flush();  // keep live tailing & crash evidence on disk (pumped every ~5 s)
    }
    if (BoolField(m, "final", false)) {
        sink.done = true;
        sink.file.flush();
        if (sink.file.is_open()) sink.file.close();
        RC_LOGI("Headset log %s complete (%zu bytes)", name.c_str(), sink.bytes);
    }
}

bool ClientSession::ApplyClientInfo(const json& m) {
    // Everything that touches the settings store or the synced-settings ownership maps
    // runs under m_syncMutex; m_mutex is only taken for the short member commit at the
    // end. Holding m_mutex across the store's Snapshot/Update would park the UDP receive
    // thread behind a settings.json write.
    std::lock_guard syncLock(m_syncMutex);
    if (!ValidSettingsUpdateEnvelope(m, m_pcKeyRevisions)) return false;
    ClientCaps caps = m_caps;
    ClientStreamSettings settings = m_settings;
    auto owned = m_ownedSettings;
    // Everything here comes off the wire, and every read is type-checked (json_field.h). A field
    // of the wrong type used to throw type_error out of the handshake and out of the receive
    // thread, where an uncaught throw is std::terminate.
    if (const auto display = m.find("display"); display != m.end() && display->is_object()) {
        const json& d = *display;
        const uint32_t eyeW = UIntField(d, "eyeWidth", caps.recommendedEyeWidth);
        if (rc::PlausibleEyeSize(eyeW)) caps.recommendedEyeWidth = eyeW;
        const uint32_t eyeH = UIntField(d, "eyeHeight", caps.recommendedEyeHeight);
        if (rc::PlausibleEyeSize(eyeH)) caps.recommendedEyeHeight = eyeH;
        const float ipd = FloatField(d, "ipd", caps.ipd);
        if (rc::PlausibleIpd(ipd)) caps.ipd = ipd;
        if (const auto rates = d.find("refreshRates"); rates != d.end() && rates->is_array()) {
            std::vector<float> valid;
            for (const auto& r : *rates) {
                if (!r.is_number()) continue;
                const float hzF = float(r.get<double>());
                if (rc::PlausibleRefreshRate(hzF)) valid.push_back(hzF);
            }
            if (!valid.empty()) caps.refreshRates = std::move(valid);
        }
        // Two eyes, four tan halves each - anything else is not a projection we can use, and the
        // shape has to be checked before indexing into it.
        if (const auto fov = d.find("fov"); fov != d.end() && fov->is_array() && fov->size() == 2 &&
                                         (*fov)[0].is_array() && (*fov)[0].size() == 4 &&
                                         (*fov)[1].is_array() && (*fov)[1].size() == 4) {
            float t[2][4];
            for (int e = 0; e < 2; e++)
                for (int k = 0; k < 4; k++) t[e][k] = FloatAt((*fov)[e], size_t(k), caps.fovTan[e][k]);
            // A61: two in-range halves can still sum to zero (0,0 / -1,1); such a pair
            // collapses SteamVR's frustum and makes the fovea placement divide by zero.
            // A block we cannot use keeps the previous one whole.
            if (rc::PlausibleFovPair(t[0][0], t[0][1]) && rc::PlausibleFovPair(t[0][2], t[0][3]) &&
                rc::PlausibleFovPair(t[1][0], t[1][1]) && rc::PlausibleFovPair(t[1][2], t[1][3]))
                std::memcpy(caps.fovTan, t, sizeof(t));
        }
    }
    if (const auto decoders = m.find("decoders"); decoders != m.end() && decoders->is_object()) {
        const json& d = *decoders;
        caps.h264 = BoolField(d, "h264", true);
        caps.hevc = BoolField(d, "hevc", true);
        caps.hevc10 = BoolField(d, "hevc10", false);
        caps.av1 = BoolField(d, "av1", false);
        caps.av110 = BoolField(d, "av110", false);
        const uint32_t mw = UIntField(d, "maxWidth", caps.maxDecodeWidth);
        if (rc::PlausibleDecodeSize(mw)) caps.maxDecodeWidth = mw;
        const uint32_t mh = UIntField(d, "maxHeight", caps.maxDecodeHeight);
        if (rc::PlausibleDecodeSize(mh)) caps.maxDecodeHeight = mh;
        // ROUND18 L3: optional fps ceiling. 0/missing = old headset, no warning.
        // Reject malformed values via the shared validator (also unit-tested).
        caps.maxFpsAtMaxRes = rc::ValidateDecodeFpsHint(UIntField(d, "maxFpsAtMaxRes", 0u));
    }
    uint64_t settingsUpdateRevision = 0;
    bool hasSettingsUpdateRevision = false;
    bool settingsSequenceValid =
        ReadSettingsUpdateRevision(m, settingsUpdateRevision, hasSettingsUpdateRevision) &&
        (!hasSettingsUpdateRevision || settingsUpdateRevision > m_headsetSettingsUpdateRevision);
    const json* settingsInfo = nullptr;
    if (HasSettingsSnapshot(m)) settingsInfo = &m.at("settings");
    std::map<std::string, int64_t> notices = m_ownershipNoticeNs;
    std::vector<std::string> ownershipMoves;
    if (settingsSequenceValid && settingsInfo) {
        json s = *settingsInfo;
        for (const char* key : kSessionSyncedKeys) {
            const auto value = s.find(key);
            if (value != s.end() && !ValidSyncedSettingValue(key, *value)) s.erase(key);
        }
        const bool hasAck = m.contains("ackPcRevisions");
        const json& revisions = ObjectField(m, hasAck ? "ackPcRevisions" : "_pcRevisions");
        // A snapshot only carries the revisions the headset had observed when it was
        // created. A delayed local-edit marker cannot make that snapshot newer, and an
        // ACK above the revision issued for that key cannot participate in ordering.
        for (const char* key : kSessionSyncedKeys) {
            const auto rev = revisions.find(key);
            uint64_t theirs = 0;
            const bool valid = rev == revisions.end() || ReadPcRevision(*rev, theirs);
            // Read-only: the UDP receive thread reads m_pcKeyRevisions under m_mutex only,
            // so operator[] here (insert-on-missing) would race it without that lock.
            const auto issuedIt = m_pcKeyRevisions.find(key);
            const uint64_t pcIssued = issuedIt == m_pcKeyRevisions.end() ? 0 : issuedIt->second;
            if (!valid || theirs > pcIssued || (m_ownedSettings.count(key) > 0 && theirs < pcIssued))
                s.erase(key);
        }
        if (const std::string codec = StrField(s, "codec"); !codec.empty()) settings.codec = codec;
        settings.tenBit = BoolField(s, "tenBit", settings.tenBit);
        if (const std::string quality = StrField(s, "vrQuality"); !quality.empty()) settings.vrQuality = quality;
        settings.vrScale = FloatField(s, "vrScale", settings.vrScale);
        settings.matchSteamVr = BoolField(s, "matchSteamVr", settings.matchSteamVr);
        settings.gazeFoveation = BoolField(s, "gazeFoveation", settings.gazeFoveation);
        const float hFovea = FloatField(s, "foveaSize", settings.foveaSize);
        settings.foveaSize = hFovea > 0.01f
                                 ? std::clamp(hFovea, rc::bounds::kFoveaSizeMin, rc::bounds::kFoveaSizeMax)
                                 : 0.0f;
        const float hPeriph = FloatField(s, "foveaPeriphery", settings.foveaPeriphery);
        settings.foveaPeriphery = hPeriph > 0.01f
                                      ? std::clamp(hPeriph, rc::bounds::kFoveaPeripheryMin, rc::bounds::kFoveaPeripheryMax)
                                      : 0.0f;
        // headsets before 1.2.1 only foveate tracked
        settings.eyesTracked = BoolField(s, "eyesTracked", settings.eyesTracked);
        settings.frameGeneration = BoolField(s, "frameGeneration", settings.frameGeneration);
        const float hz = FloatField(s, "refreshRate", settings.refreshRate);
        if (rc::PlausibleRefreshRate(hz)) settings.refreshRate = hz;
        const int vrMbps = IntField(s, "vrBitrateMbps", settings.vrBitrateMbps);
        settings.vrBitrateMbps = vrMbps ? std::clamp(vrMbps, rc::bounds::kVrBitrateMin, rc::bounds::kVrBitrateMax) : 0;
        const int desktopMbps = IntField(s, "desktopBitrateMbps", settings.desktopBitrateMbps);
        settings.desktopBitrateMbps =
            desktopMbps ? std::clamp(desktopMbps, rc::bounds::kDesktopBitrateMin, rc::bounds::kDesktopBitrateMax) : 0;
        settings.desktopFps = IntField(s, "desktopFps", settings.desktopFps);
        settings.adaptiveBitrate = BoolField(s, "adaptiveBitrate", settings.adaptiveBitrate);
        settings.debugEncodeScalePct =
            std::clamp(IntField(s, "debugEncodeScalePct", settings.debugEncodeScalePct), 0, 100);  // ROUND20 L17
        settings.streamAudio = BoolField(s, "streamAudio", settings.streamAudio);
        settings.micPassthrough = BoolField(s, "micPassthrough", settings.micPassthrough);
        const bool hasNsStrength = s.contains("micNoiseStrength") && s["micNoiseStrength"].is_number();
        const bool hasLegacyNs = s.contains("micNoiseSuppression") && s["micNoiseSuppression"].is_number_integer();
        settings.micNoiseSuppression = std::clamp(
            hasLegacyNs ? s["micNoiseSuppression"].get<int>() : settings.micNoiseSuppression, 0, 2);
        if (hasNsStrength) {
            const float hStr = FloatField(s, "micNoiseStrength", settings.micNoiseStrength);
            settings.micNoiseStrength =
                std::clamp(hStr, rc::bounds::kMicNoiseStrengthMin, rc::bounds::kMicNoiseStrengthMax);
            if (!hasLegacyNs)
                settings.micNoiseSuppression = rc::bounds::NoiseStrengthToLegacyLevel(settings.micNoiseStrength);
        } else if (hasLegacyNs) {
            settings.micNoiseStrength = rc::bounds::LegacyNoiseLevelToStrength(settings.micNoiseSuppression);
        }
        if (s.contains("micVolume") && s["micVolume"].is_number()) {
            const float hVol = FloatField(s, "micVolume", settings.micVolume);
            settings.micVolume = std::clamp(hVol, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax);
        }
        settings.micMonitor = BoolField(s, "micMonitor", settings.micMonitor);
        // 头显改了某个可同步项（值与 PC 推过去的不一样）→ 这一项的所有权归它，PC 不再推。
        // §7 根因 1: the extended set adds the foveation/fovea/audio keys the UIs share.
        for (const char* key : kSessionSyncedKeys) {
            if (std::string(key) == rc::synced::kStreamProfile || !s.contains(key)) continue;
            auto it = owned.find(key);
            if (it == owned.end()) continue;
            const json& incomingVal = s[key];
            const bool sameVal = (it->second == incomingVal) ||
                                 ((it->second.is_number_float() || incomingVal.is_number_float()) &&
                                  it->second.is_number() && incomingVal.is_number() &&
                                  std::fabs(it->second.get<double>() - incomingVal.get<double>()) <= 0.001);
            if (sameVal) continue;
            owned.erase(it);
            if (std::string(key) == "micNoiseStrength") owned.erase("micNoiseSuppression");
            // A19 audit #5: an ownership move used to be silent on both ends - say
            // so on the existing notice channel instead. The same key stays quiet
            // for 10 s: one settings batch can move several keys, and repeated
            // edits must not spam the headset.
            const int64_t now = rc::NowNs();
            if (now - notices[key] > 10'000'000'000LL) {
                notices[key] = now;
                ownershipMoves.push_back(key);
            }
        }
        if (!AdoptHeadsetOwnedSettingsLocked(settings, owned)) return false;
        {
            std::lock_guard lock(m_mutex);
            m_caps = std::move(caps);
            m_settings = std::move(settings);
            m_ownedSettings = std::move(owned);
            m_ownershipNoticeNs = std::move(notices);
            if (hasSettingsUpdateRevision) m_headsetSettingsUpdateRevision = settingsUpdateRevision;
        }
        for (const auto& key : ownershipMoves) {
            SendControl({{"type", rc::msg::kNotice},
                         {"level", "info"},
                         {"text", SyncedKeyTitle(key) + " is now controlled by the headset."}});
        }
        return true;
    }
    {
        std::lock_guard lock(m_mutex);
        m_caps = std::move(caps);
    }
    return true;
}

rc::VideoCodec ClientSession::ChooseCodec(bool forVr, const Settings& pc) const {
    // The pure decision lives in stream_config.h; this method only gathers the
    // live inputs (TASK-COMBO-SWEEP-2026-11-21). pc is the caller's store snapshot:
    // reading the store here would run under m_mutex in StartVr/StartDesktop.
    std::string pref = m_settings.codec;
    if (pref == "auto") pref = pc.codec;
    (void)forVr;
    return ChooseStreamCodec(App::Get().Caps(), m_caps, m_settings.tenBit, pref);
}

// ---------------------------------------------------------------------------

void ClientSession::MeasurePoseWait(int64_t receivedNs) {
    int64_t wait = 0, period = 0;
    if (!App::Get().Bridge().PoseWaitNs(receivedNs, wait, period) || period <= 0) {
        m_poseWaits.clear();
        return;
    }
    if (period != m_poseWaitPeriodNs) m_poseWaits.clear();
    m_poseWaitPeriodNs = period;
    m_poseWaits.push_back(wait);
    if (receivedNs - m_poseWaitSentNs < 1'000'000'000LL) return;
    m_poseWaitSentNs = receivedNs;
    if (m_poseWaits.size() < 30) {
        m_poseWaits.clear();
        return;
    }
    // Averaged as angles on the period's circle: a pose that just missed a pickup waits almost
    // a whole period, and is the same story as one that just made it.
    const double p = double(period), k = 6.283185307 / p;
    double sinSum = 0, cosSum = 0;
    for (int64_t w : m_poseWaits) {
        sinSum += std::sin(double(w) * k);
        cosSum += std::cos(double(w) * k);
    }
    double mean = std::atan2(sinSum, cosSum) / k;
    if (mean < 0) mean += p;
    // Each one against that, within half a period either way; the 2% that waited least.
    std::vector<double> waited;
    waited.reserve(m_poseWaits.size());
    for (int64_t w : m_poseWaits) {
        double d = std::fmod(double(w) - mean, p);
        if (d > p * 0.5) d -= p;
        else if (d < -p * 0.5) d += p;
        waited.push_back(mean + d);
    }
    m_poseWaits.clear();
    const size_t low = waited.size() / 50;
    std::nth_element(waited.begin(), waited.begin() + low, waited.end());
    SendControl({{"type", rc::msg::kVrPoseWait},
                 {"waitNs", int64_t(mean)},
                 {"lowNs", int64_t(waited[low])},
                 {"periodNs", period}});
}

void ClientSession::SendServerInfo() {
    // Read under the lock: NotifyVrState rewrites these strings from the VR stream thread.
    std::string vrState;
    {
        std::lock_guard lock(m_mutex);
        vrState = m_vrState;
    }
    const Settings s = SettingsStore::Get().Snapshot();
    const EncoderCaps& caps = App::Get().Caps();
    const auto route = audio::ResolveRoute(s.audioDevices);
    const auto svr = steamvr::SteamVrPath();
    json pcRevisions = json::object();
    json ownedSettings = OwnedSettingsJson(&pcRevisions);
    json info{
        {"type", rc::msg::kServerInfo},
        {"pcName", s.pcName},
        {"serverId", s.serverId},
        {"version", App::Get().Version()},
        {"os", WindowsVersion()},
        {"gpu", App::Get().Gpu().name},
        {"vrBitrateMbps", s.vrBitrateMbps},
        {"externalEyeTracking", s.externalEyeTracking},
        {"vrPhaseSlip", true},  // "slipNs" in vr.phase is understood
        {"encoder",
         {{"backend", caps.backend}, {"h264", caps.h264}, {"hevc", caps.hevc}, {"av1", caps.av1},
          {"hevc10", caps.hevc10}, {"av110", caps.av110}}},
        {"steamvr",
         {{"installed", svr.has_value()}, {"running", steamvr::IsRunning()},
          {"driverRegistered", steamvr::IsDriverRegistered()}}},
        {"openxr", {{"rincastActive", openxr::IsRinCastActive()}}},
        {"audioDriver", {{"speaker", route.speaker != nullptr}, {"microphone", route.micFeed != nullptr},
                         {"devices", route.micSet.empty() ? route.speakerSet : route.micSet}}},
        {"account", s.cloudUserName},
        {"remote", m_remote},
        {"vrState", vrState},
        // 可同步的共享设置：只推 PC 仍然拥有的那些项（头显改过的项所有权已收回）。
        // 码率不算：头显已有「跟随 PC」的 0 值语义，双向覆盖会破坏它。
        {"settings", std::move(ownedSettings)},
        {"pcRevisions", std::move(pcRevisions)},
    };
    // A19 audit #10: an optional additive short code for "what's wrong on this PC"
    // (see DiagnosisCode). A json key, not a protocol field - protocol.h is untouched
    // and old headsets ignore keys they don't know. Absent when nothing is wrong.
    if (const std::string diagnosis = DiagnosisCode(); !diagnosis.empty()) info["diagnosis"] = diagnosis;
    SendControl(info);
}

// The synced settings the PC still owns, as a json object for server.info.
json ClientSession::OwnedSettingsJson(json* revisions) {
    std::lock_guard lock(m_mutex);
    json out = json::object();
    if (revisions) *revisions = json::object();
    for (const auto& [k, v] : m_ownedSettings) {
        if (k == rc::synced::kStreamProfile) continue;
        out[k] = v;
        if (revisions) {
            const auto it = m_pcKeyRevisions.find(k);
            (*revisions)[k] = it == m_pcKeyRevisions.end() ? 0 : it->second;
        }
    }
    return out;
}

void ClientSession::OwnSyncedSettings(const json& changed) {
    const json normalized = NormalizePcSettingsChanges(changed);
    // m_syncMutex serializes the store write and the ownership bookkeeping against
    // ApplyClientInfo/AdoptHeadsetOwnedSettings; m_mutex is not held across the store's
    // disk I/O (the UDP receive thread locks it for every pose packet).
    std::lock_guard syncLock(m_syncMutex);
    uint64_t revision = 0;
    if (!SettingsStore::Get().Update([&](Settings& s) { revision = ApplyPcSettingsEdit(s, normalized); }))
        throw std::runtime_error("Failed to save settings");
    const Settings s = SettingsStore::Get().Snapshot();
    const json values = s.ToJson(true);
    std::lock_guard lock(m_mutex);
    m_pcRevision = revision;
    // §7 根因 1: the extended set adds the foveation/fovea/audio keys the UIs share. The
    // combined gaze-foveation switch is special-cased: the PC field is foveatedEncoding,
    // the wire/headset key is gazeFoveation (the headset's canonical name).
    for (const char* key : kSessionSyncedKeys) {
        if (std::string(key) == "gazeFoveation") continue;
        if (!normalized.contains(key)) continue;
        m_ownedSettings[key] = values[key];
        m_pcKeyRevisions[key] = m_pcRevision;
    }
    if (normalized.contains("foveatedEncoding")) {
        m_ownedSettings["gazeFoveation"] = values["foveatedEncoding"];
        m_pcKeyRevisions["gazeFoveation"] = m_pcRevision;
        m_settings.gazeFoveation = s.foveatedEncoding;
    }
    // §7: mirror the headset-shared audio keys into the in-memory settings so the PC UI
    // reflects adopted values without waiting for the store round-trip.
    if (normalized.contains("streamAudio")) m_settings.streamAudio = s.streamAudio;
    if (normalized.contains("micPassthrough")) m_settings.micPassthrough = s.micPassthrough;
    if (normalized.contains("micNoiseSuppression")) m_settings.micNoiseSuppression = std::clamp(s.micNoiseSuppression, 0, 2);
    if (normalized.contains("micNoiseStrength")) m_settings.micNoiseStrength = std::clamp(s.micNoiseStrength, rc::bounds::kMicNoiseStrengthMin, rc::bounds::kMicNoiseStrengthMax);
    if (normalized.contains("micVolume")) m_settings.micVolume = std::clamp(s.micVolume, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax);
    if (normalized.contains("micMonitor")) m_settings.micMonitor = s.micMonitor;
    if (normalized.contains("foveaSize")) m_settings.foveaSize = s.foveaSize;
    if (normalized.contains("foveaPeriphery")) m_settings.foveaPeriphery = s.foveaPeriphery;
    if (normalized.contains(rc::synced::kCodec)) m_settings.codec = s.codec;
    if (normalized.contains(rc::synced::kTenBit)) m_settings.tenBit = s.tenBit;
    if (normalized.contains(rc::synced::kAdaptiveBitrate)) m_settings.adaptiveBitrate = s.adaptiveBitrate;
    if (normalized.contains(rc::synced::kDesktopFps)) m_settings.desktopFps = s.desktopFps;
}

void ClientSession::SendMonitors() {
    auto monitors = EnumerateMonitors();
    json list = json::array();
    for (const auto& mon : monitors)
        list.push_back({{"id", mon.id},
                        {"name", mon.name},
                        {"index", mon.index},
                        {"width", mon.width},
                        {"height", mon.height},
                        {"primary", mon.primary},
                        {"refreshHz", mon.refreshHz}});
    {
        std::lock_guard lock(m_mutex);
        m_monitors = monitors;
    }
    SendControl({{"type", rc::msg::kMonitors}, {"monitors", list}});
}

void ClientSession::OnMonitorsChanged() {
    Enqueue(json{{"type", "_monitors"}});
}

void ClientSession::OnSettingsChanged(const json& changed) {
    // A89: a manual write of a dimension auto owns locks that dimension until
    // ClearLocks() (DECISION-TABLE §3.1). The old "turn autoTune off and back on"
    // hand-over is gone with the switch and the persisted key - there is no
    // longer any write that clears a lock. Cbr and Fovea keep the lock rule.
    {
        std::lock_guard lock(m_mutex);
        if (changed.contains("qualityProfileCbr")) m_autoTune.MarkManual(rc::AutoDim::Cbr);
        if (changed.contains("foveatedEncoding")) m_autoTune.MarkManual(rc::AutoDim::Fovea);
    }
    if (changed.contains("recordLogs") && !SettingsStore::Get().Snapshot().recordLogs) CloseHmdLogs();
    if (changed.contains("desktopInput")) ApplyInputSetting(true);
    if (changed.contains("streamAudio") || changed.contains("micPassthrough") ||
        changed.contains("audioDevices") || changed.contains("playOnPcToo") || changed.contains("switchDefaultAudio"))
        Enqueue(json{{"type", "_audio"}});
    Enqueue(json{{"type", "_serverInfo"}});
}

void ClientSession::OnStreamProfileChanged() {
    Enqueue(json{{"type", "_profile"}});
}

void ClientSession::OnExternalGaze(const rc::GazePayload& gaze) {
    m_lastExternalGazeNs.store(rc::NowNs(), std::memory_order_relaxed);
    std::lock_guard lock(m_mutex);
    if (m_vr) m_vr->SetGaze(gaze);
}

void ClientSession::ResetAutoscale() {
    {
        std::lock_guard lock(m_mutex);
        m_autoscale.Reset();
        m_autoTune.ResetEpisodes();  // a manual reset starts a fresh episode for auto as well
    }
    RC_LOGI("L7 autoscale: reset to 100% by the user");
    OnStreamProfileChanged();
}

// ---------------------------------------------------------------------------
// PLAN-AUTO-TUNE (P1 + P3). LogAutoCapability: one read-only line per session
// summarising the device's own capability answers and the PC settings auto may
// move. RunAutoTune: called from the kStats handler with m_mutex held, only
// when Settings::autoTune is on - it classifies the tick, logs the signals
// line on a 30 s cadence, and applies at most one action: a settings write plus
// OnStreamProfileChanged for CBR/foveation, the session's own effective profile
// for the picture rung (A84 - auto never writes the slider).
// Design authority: AUTO-TUNE-2026-11-19/DECISION-TABLE.md.
// ---------------------------------------------------------------------------

// A86b: the user-facing slider and its floor are gone. What stays here is the one
// piece of session state the pure rc::EffectiveProfileRung cannot hold: which rung
// auto last chose. -1 = not chosen yet, which the pure rule turns into 1 (balanced).
// Caller rule: the Locked variant runs with m_mutex held.
int ClientSession::EffectiveProfileLocked() {
    if (const int forced = ForcedRung(); forced >= 0) return m_autoProfileEff = forced;
    m_autoProfileEff = rc::EffectiveProfileRung(m_autoProfileEff);
    return m_autoProfileEff;
}

int ClientSession::EffectiveProfile() {
    std::lock_guard lock(m_mutex);
    return EffectiveProfileLocked();
}

Settings ClientSession::EffectiveSettings(const Settings& pc) {
    Settings eff = pc;
    eff.streamProfile = EffectiveProfile();
    return eff;
}

// A84 §2's clean-side evidence, from the same two readings A81 put in the log:
// the brake line the CURRENT rung pays and the device's own idle queue. This is
// queue_guard.h's `dipAt` formula READ (never copied state, never the guard's
// numbers touched) with the floor term at its no-feedback value: the real line
// only ever sits higher (max with floor + floorExtraMs), so demanding the queue
// be under this one is the strict side of the pair - exactly what video_sender.cpp
// prints when the guard has not seen a report yet.
static double ProfileDipAtMs(int profileId) {
    const rc::StreamProfileParams p = rc::ProfileParams(rc::ProfileFromId(profileId));
    return std::max(p.targetQueueMs + p.bandMs, p.floorExtraMs);
}

void ClientSession::LogAutoCapability() {
    ClientCaps caps;
    {
        std::lock_guard lock(m_mutex);
        caps = m_caps;
    }
    const Settings pc = SettingsStore::Get().Snapshot();
    std::string rates;
    for (float r : caps.refreshRates) {
        if (!rates.empty()) rates += '/';
        rates += std::to_string(int(r + 0.5f));
    }
    // A84 §6: what the slider means now (a floor) and what the streams run at. The
    // pair is printed together because they differ during exactly the sessions that
    // matter: a latency-first slider (streamProfile=0) on a link with room. Appended
    // at the END of this line - logpair.py / analyze_dual.py anchor on the fields
    // before it, and the parser regexes here are not end-anchored.
    const int effProfile = EffectiveProfile();
    RC_LOGI("AUTO: capability device=%s serial=%s decoders=h264:%d hevc:%d hevc10:%d av1:%d av110:%d "
            "maxDecode=%ux%u maxFpsAtMaxRes=%u refresh=[%s] eye=%ux%u | autoTune=%d encodeScalePct=%d "
            "l7Autoscale=%d streamProfile=%d qualityProfileCbr=%d profileControlsVideo=%d foveatedEncoding=%d "
            "vrBitrateMbps=%d pcBitrateWins=%d adaptiveBitrate=%d codec=%s tenBit=%d effProfile=%d",
            m_hello.model.c_str(), m_hello.deviceId.c_str(), caps.h264, caps.hevc, caps.hevc10, caps.av1,
            caps.av110, caps.maxDecodeWidth, caps.maxDecodeHeight, caps.maxFpsAtMaxRes, rates.c_str(),
            caps.recommendedEyeWidth, caps.recommendedEyeHeight, 1 /* A89: always on */, pc.encodeScalePct,
            int(pc.l7Autoscale), pc.streamProfile, int(pc.qualityProfileCbr), 0,  // A86b: profileControlsVideo removed
            int(pc.foveatedEncoding), pc.vrBitrateMbps, int(pc.pcBitrateWins), int(pc.adaptiveBitrate),
            pc.codec.c_str(), int(pc.tenBit), effProfile);
}

void ClientSession::RunAutoTune(std::unique_lock<std::mutex>& lock, const Settings& pc) {
    // lock holds m_mutex on entry and on exit; pc is the store snapshot the kStats
    // handler took before locking (never snapshot the store under m_mutex).
    // A84b §1: this used to be `if (!pc.autoTune) return;` - the enable decision
    // made here, where no test can reach it. The decision is fed INTO the layer
    // (rc::AutoTune::Config::enabled) and enforced in rc::AutoTune::Update; what is
    // left below reads the same stored flag back, so the layer is still the one
    // place that decides, and this call site only skips gathering signals and
    // printing the 30 s line for an install that opted out (DECISION-TABLE §4).
    m_autoTune.SetEnabled(true);  // A89: always on; no settings key or UI switch exists
    if (!m_autoTune.Enabled()) return;
    const ClientStreamSettings st = m_settings;
    const auto vs = m_vr ? m_vr->Stats() : VideoSenderStats{};

    // The effective rate StartVr built the stream with (its own validation of
    // the headset's refresh choice).
    const float nominal = ResolveVrRefreshRate(st.refreshRate, m_caps.refreshRates);
    // A82-M2: the clamp fired exactly when the fallback rewrote the request - back() is
    // itself in the list, so an unclamped nominal always equals st.refreshRate. The WARN
    // rides the existing 30 s signals gate below because RunAutoTune runs on every stats
    // tick; unthrottled it would spam. Fallback value untouched (stage F call, A82 §3 F3).
    const bool nominalClamped = nominal != st.refreshRate;

    rc::BottleneckSignal sig;
    sig.decodeMs = vs.clientDecodeMs;
    const double nominalFps = m_vr ? double(m_vr->Config().fps) : 0.0;
    sig.decodeBudgetMs = rc::EffectiveDecodeBudgetMs(m_caps.maxFpsAtMaxRes, nominalFps);  // the ladder's own budget formula
    sig.droppedFps = m_vr ? double(vs.droppedFps) : -1.0;
    sig.gameFps = double(vs.gameFps);
    sig.nominalFps = double(nominal);
    sig.qp = double(vs.qp);
    sig.av1Qp = m_vr && std::string(CodecName(m_vr->Config().codec)) == "AV1";
    sig.mbps = vs.mbps;
    sig.ceilingKbps = vs.bitrateKbps;
    sig.queueMs = vs.queueMs;
    sig.loss = vs.lossAvg;
    sig.lastFrameNs = vs.lastFrameNs;
    sig.lastFeedbackNs = vs.lastFeedbackNs;
    sig.streamActive = m_vr && m_vr->Running() && !m_vr->Paused();

    Settings eff = pc;
    eff.streamProfile = EffectiveProfileLocked();
    rc::AutoTuneInput in = BuildAutoTuneInput(eff, st, m_vr ? m_vr->Config() : VrStreamConfig{});
    in.dipAtMs = ProfileDipAtMs(eff.streamProfile);
    const int64_t now = rc::NowNs();

    const auto r = m_autoTune.UpdateWithEvidence(sig, in, now);
    if (!sig.streamActive || !rc::HasFreshSignals(sig, now)) return;

    // P1: the 30 s signals line (DECISION-TABLE §4) - autoTune only, so an
    // opted-out install sees nothing new beyond the one capability line.
    if (!m_autoSignalLogNs || now - m_autoSignalLogNs >= 30'000'000'000LL) {
        m_autoSignalLogNs = now;
        // A84b §4 (TASK-A84b): the profile pair rides this line because it is the
        // only PERIODIC line this file owns, and the whole point of A84 was to make
        // the next field round attributable. The capability line that used to carry
        // effProfile is printed once per session, and a reader who sees 1407 guard
        // dips cannot tell from it what the streams were built at four minutes later.
        // effProfile is the rung the streams ARE built at (the same number
        // StartVr/StartDesktop feed the encoder, the same word the capability line
        // uses, and the same thing the 3 s `Stream N latency: profile=` field
        // already names - it is built from EffectiveSettings now); profileFloor is
        // the slider the user set, which is the number you need beside it to tell an
        // auto move from a user move. Appended at the END: the existing field names
        // and order are byte-for-byte what the log readers anchor on.
        RC_LOGI("AUTO: signals %s fps=%.0f game=%.0f qp=%.1f wire=%.1f ceiling=%u queue=%.0f loss=%.1f%% "
                "decode=%.1f/%.1f ms dropped=%.1f effProfile=%d profileFloor=%d",
                rc::BottleneckName(r.cls), vs.fps, vs.gameFps, vs.qp, vs.mbps, vs.bitrateKbps, vs.queueMs,
                vs.lossAvg * 100.0, sig.decodeMs, sig.decodeBudgetMs, vs.droppedFps, eff.streamProfile,
                kStartRungForLog);
        if (nominalClamped)
            RC_LOGW("Refresh clamp (autoTune mirror of the StartVr stream-build clamp): %.0f Hz requested, not in "
                    "the device's enumerated list [%s] - nominal %.0f Hz (the top entry)",
                    st.refreshRate, A82RateList(m_caps.refreshRates).c_str(), nominal);
    }

    // Session-level decode-bound relief: AutoTune::Update leaves Bottleneck::DecodeBound
    // to L7, so when L7 is off (or before cutting resolution) a session that climbed to
    // Quality (QP floor 12) can stay decode-bound indefinitely. Step back down in place
    // (2 -> 1, QP 12 -> 16) after 8 s of sustained decode-over-budget and hold climbs for 120 s.
    const bool decodeOverBudget =
        r.cls == rc::Bottleneck::DecodeBound && sig.decodeMs > 0 && sig.decodeBudgetMs > 0 &&
        sig.decodeMs > sig.decodeBudgetMs;
    if (decodeOverBudget && eff.streamProfile > 1 && ForcedRung() < 0) {
        if (!m_decodeBoundSinceNs) m_decodeBoundSinceNs = now;
        if (now - m_decodeBoundSinceNs >= 8'000'000'000LL) {
            const int from = eff.streamProfile;
            m_autoProfileEff = rc::ClampProfileId(eff.streamProfile - 1);
            const double heldSec = double(now - m_decodeBoundSinceNs) / 1e9;
            m_decodeBoundSinceNs = 0;
            m_decodeProfileHoldUntilNs = now + 120'000'000'000LL;
            m_autoTune.NoteLadderStep(now);
            const bool hasVr = bool(m_vr);
            if (hasVr) m_vr->ApplyProfileRung(m_autoProfileEff);
            const rc::StreamProfileParams np = rc::ProfileParams(rc::ProfileFromId(m_autoProfileEff));
            RC_LOGI("AUTO: decode-bound profile %d -> %d down (decode %.1f/%.1f ms held %.0f s, "
                    "vr=%d, qpFloor %u, brake %.0f ms, climb held 120 s)",
                    from, m_autoProfileEff, sig.decodeMs, sig.decodeBudgetMs, heldSec, int(hasVr), np.minQp,
                    np.targetQueueMs);
            return;
        }
    } else {
        m_decodeBoundSinceNs = 0;
    }

    if (r.action == rc::AutoAction::None) return;
    if (r.action == rc::AutoAction::ProfileUp && now < m_decodeProfileHoldUntilNs) return;
    if ((r.action == rc::AutoAction::ProfileUp || r.action == rc::AutoAction::ProfileDown) && ForcedRung() >= 0)
        return;
    if (r.action == rc::AutoAction::LogOnly) {
        // The classification flaps across a tier boundary when a game hovers at the
        // 0.75x-of-target edge (observed every 5 s on-device): a repeated same-key line
        // logs at most every 30 s; a real state change logs immediately.
        const std::string key = std::string(rc::BottleneckName(r.cls)) + " -> " + r.reason;
        const int64_t nowNs = rc::NowNs();
        if (key == m_lastAutoLogKey && nowNs - m_lastAutoLogNs < 30'000'000'000LL) return;
        m_lastAutoLogKey = key;
        m_lastAutoLogNs = nowNs;
        RC_LOGI("AUTO: %s -> %s", rc::BottleneckName(r.cls), r.reason);
        return;
    }
    const char* dimName = r.action == rc::AutoAction::CbrOff    ? "qualityProfileCbr=false"
                          : r.action == rc::AutoAction::FoveaOn ? "foveatedEncoding=true"
                          : r.action == rc::AutoAction::ProfileUp ? "streamProfile up"
                                                                : "streamProfile down";
    RC_LOGI("AUTO: %s (qp %.1f, wire %.1f of %u kbps, queue %.0f ms, loss %.1f%%) -> %s (%s)",
            rc::BottleneckName(r.cls), sig.qp, sig.mbps, sig.ceilingKbps, sig.queueMs, sig.loss * 100.0, dimName,
            r.reason);
    bool needRebuild = true;
    switch (r.action) {
        case rc::AutoAction::CbrOff: {
            // Settings write does disk I/O: release m_mutex, serialize on m_syncMutex.
            lock.unlock();
            bool saved = false;
            {
                std::lock_guard syncLock(m_syncMutex);
                saved = SettingsStore::Get().Update([](Settings& s) { s.qualityProfileCbr = false; });
            }
            lock.lock();
            if (!saved) return;
            EnqueueLocked(json{{"type", "_pushUi"}});
            break;
        }
        case rc::AutoAction::FoveaOn: {
            lock.unlock();
            bool saved = false;
            {
                std::lock_guard syncLock(m_syncMutex);
                saved = EnableAutoFoveationLocked();
            }
            lock.lock();
            if (!saved) return;
            EnqueueLocked(json{{"type", "_serverInfo"}});
            EnqueueLocked(json{{"type", "_pushUi"}});
            break;
        }
        // A84: the picture rung is NOT a settings write any more. Moving the synced
        // key would move the user's floor with it - which is how the slider became a
        // ceiling nobody could climb back over. It is session state.
        // A87/A99: it used to fall through to the rebuild below, costing 46 s with
        // no VR frame while SteamVR reopened shared textures. A tier move now updates
        // the sender brake and encoder QP/VBV in place; the persistent live rung also
        // survives internal encoder rebuilds (see VrStream::ApplyProfileRung).
        case rc::AutoAction::ProfileDown:
        case rc::AutoAction::ProfileUp: {
            const int from = eff.streamProfile;
            m_autoProfileEff = rc::ClampProfileId(r.profileId);
            // A84 §6: the transition gets its own line, so the one above keeps every
            // field name and order the log readers anchor on. Old -> new, the
            // direction, how long the evidence behind it had been continuous, the
            // floor it is allowed to sit under only until the link calms, and the
            // two A81 readings that justified it.
            RC_LOGI("AUTO: profile %d -> %d %s (floor %d, %s held %.0f s, dipAt %.0f ms, queue %.0f ms, "
                    "decode %.1f ms, classifier %s)",
                    from, m_autoProfileEff, r.action == rc::AutoAction::ProfileUp ? "up" : "down",
                    kStartRungForLog, r.action == rc::AutoAction::ProfileUp ? "headroom" : "pressure",
                    double(r.evidenceNs) / 1e9, in.dipAtMs, sig.queueMs, sig.decodeMs,
                    rc::BottleneckName(r.cls));
            // lock holds m_mutex again here, so m_vr is safe to touch. The
            // persistent live rung feeds the sender brake, encoder QP/VBV and any
            // later internal encoder rebuild.
            const bool hasVr = bool(m_vr);
            if (hasVr) m_vr->ApplyProfileRung(m_autoProfileEff);
            // The handoff is synchronous, the encoder ACK is not: NVENC (or the
            // refusal warning) reports on its own thread. Keep the anchored prefix
            // and append the requested profile's full rate-control shape.
            const rc::StreamProfileParams np = rc::ProfileParams(rc::ProfileFromId(m_autoProfileEff));
            RC_LOGI("AUTO: tier applied in place - no stream rebuild, no black frame "
                    "(vr=%d, qpFloor %u, brake %.0f ms) vbvPct %u, encoderAck async, visual unverified",
                    int(hasVr), np.minQp, np.targetQueueMs, np.vbvFramesPercent);
            needRebuild = false;
            break;
        }
        default:
            return;
    }
    // CBR/foveation are settings writes: the user's own channel takes this same
    // rebuild path (App::ApplySettingSideEffects -> OnStreamProfileChanged).
    if (needRebuild) EnqueueLocked(json{{"type", "_profile"}});
}

void ClientSession::RestartVideoForProfile(bool vr, bool desktop) {
    // R32 P0-1: worker thread without m_mutex - use a locked copy, never the member.
    const bool hadVr = vr && bool(VrOf());
    if (hadVr) RestartVr();
    json monitors = json::array();
    if (desktop) {
        std::lock_guard lock(m_mutex);
        for (auto& [id, d] : m_desktop) monitors.push_back(d->Monitor().id);
    }
    if (!monitors.empty()) StartDesktop(json{{"monitors", monitors}});
    RC_LOGI("Settings batch: rebuilt vr=%d desktop=%zu", int(hadVr), monitors.size());
}

void ClientSession::StartDesktop(const json& m) {
    {
        std::lock_guard lock(m_queueMutex);
        m_restartDesktop = false;
        if (!m_restartVr) m_restartDueNs = 0;
    }
    const Settings pc = SettingsStore::Get().Snapshot();
    std::vector<MonitorInfo> monitors = EnumerateMonitors();
    std::vector<std::string> wanted;
    if (m.contains("monitors") && m["monitors"].is_array())
        for (const auto& id : m["monitors"])
            if (id.is_string()) wanted.push_back(id.get<std::string>());
    StopDesktop();

    ClientCaps caps;
    ClientStreamSettings st;
    rc::VideoCodec defaultCodec;
    bool vrLive = false;
    {
        std::lock_guard lock(m_mutex);
        m_monitors = monitors;
        caps = m_caps;
        st = m_settings;
        defaultCodec = ChooseCodec(false, pc);
        // R32 P0-1: read under the lock, used below without it (the two-pass squeeze VR asks for).
        vrLive = m_vr != nullptr;
    }
    std::vector<const MonitorInfo*> selected;
    for (const auto& mon : monitors)
        if (wanted.empty() || std::find(wanted.begin(), wanted.end(), mon.id) != wanted.end()) selected.push_back(&mon);
    if (selected.empty()) return;

    double totalPixels = 0;
    for (auto* mon : selected) totalPixels += double(mon->width) * mon->height;

    // On hybrid laptops / multi-GPU rigs, a monitor may live on an iGPU whose encoder
    // capabilities differ from the dGPU (App::Get().Caps()). Probe each distinct adapter
    // LUID once so an iGPU monitor never starts with a dGPU-only codec (e.g. AV1 / 10-bit).
    const GpuInfo& primaryGpu = App::Get().Gpu();
    std::map<uint64_t, EncoderCaps> adapterCapsCache;
    auto capsForAdapter = [&](const LUID& luid) -> EncoderCaps {
        if (luid.LowPart == primaryGpu.luid.LowPart && luid.HighPart == primaryGpu.luid.HighPart) {
            return App::Get().Caps();
        }
        const uint64_t key = (uint64_t(uint32_t(luid.HighPart)) << 32) | uint64_t(luid.LowPart);
        if (auto it = adapterCapsCache.find(key); it != adapterCapsCache.end()) return it->second;
        EncoderCaps probed = App::Get().Caps();
        if (auto ad = AdapterByLuid(luid)) {
            const GpuInfo info = DescribeAdapter(ad.Get());
            if (auto dev = CreateDevice(ad.Get())) {
                probed = ProbeEncoderCaps(dev.Get(), info.vendorId);
            }
        }
        adapterCapsCache[key] = probed;
        return probed;
    };
    const std::string codecPref = (st.codec == "auto") ? pc.codec : st.codec;

    // A84: the saved streamProfile is the FLOOR, the stream is built at the effective
    // rung auto may have raised or lowered. Everything else in the snapshot is copied
    // verbatim, and nothing is written back to Settings (the floor is the only value
    // the persisted key, the UI slider and the headset ever see).
    const Settings eff = EffectiveSettings(pc);
    json streams = json::array();
    std::map<uint8_t, std::shared_ptr<DesktopStream>> created;
    for (auto* mon : selected) {
        const EncoderCaps monCaps = capsForAdapter(mon->adapterLuid);
        const rc::VideoCodec chosenCodec =
            (mon->adapterLuid.LowPart == primaryGpu.luid.LowPart && mon->adapterLuid.HighPart == primaryGpu.luid.HighPart)
                ? defaultCodec
                : ChooseStreamCodec(monCaps, caps, st.tenBit, codecPref);
        // The settings -> config synthesis is a pure function now (stream_config.h,
        // TASK-COMBO-SWEEP-2026-11-21); the fps / bitrate / decode-limit fill moved
        // there VERBATIM. Monitor selection, stream ids and creation stay here.
        DesktopStreamConfig cfg = BuildDesktopStreamConfig(eff, st, chosenCodec, m_slowPath, vrLive, *mon,
                                                           totalPixels, int(selected.size()), caps);
        const ResolvedCodec safe = ResolveCodecForCaps(cfg.codec, cfg.tenBit, monCaps, caps.hevc, caps.av1);
        if (safe.downgraded) {
            RC_LOGW("Desktop %s: adapter (%s) cannot encode %s%s; falling back to %s%s", mon->id.c_str(),
                    monCaps.backend.c_str(), CodecName(cfg.codec), cfg.tenBit ? " 10-bit" : "",
                    CodecName(safe.codec), safe.tenBit ? " 10-bit" : "");
            cfg.codec = safe.codec;
            cfg.tenBit = safe.tenBit;
        }
        RC_LOGI("Desktop monitor %s (%s): %dx%d rot=%d adapterLuid=%08lx:%08lx backend=%s codec=%s%s -> %ux%u @%.0f fps",
                mon->id.c_str(), mon->name.c_str(), mon->width, mon->height, mon->rotation,
                static_cast<unsigned long>(mon->adapterLuid.HighPart),
                static_cast<unsigned long>(mon->adapterLuid.LowPart), monCaps.backend.c_str(),
                CodecName(cfg.codec), cfg.tenBit ? " 10-bit" : "", cfg.width, cfg.height, cfg.fps);
        const uint8_t streamId = uint8_t(rc::kFirstMonitorStreamId + mon->index);
        if (streamId >= rc::kMaxStreams) continue;
        auto ds = std::make_shared<DesktopStream>(m_connection.get(), streamId, *mon, cfg);
        streams.push_back(ds->Describe());
        created[streamId] = std::move(ds);
    }
    if (m_closed.load(std::memory_order_acquire)) {
        RC_LOGW("Desktop: session closed while the streams were being built; %zu dropped instead", created.size());
        return;
    }
    SendControl({{"type", rc::msg::kStreamConfig}, {"kind", "desktop"}, {"streams", streams}});
    if (!pc.desktopInput)
        SendControl({{"type", rc::msg::kNotice},
                     {"level", "info"},
                     {"key", "notice.inputDisabled"},
                     {"text", "This PC has the headset's mouse and keyboard turned off. You can still watch."}});
    // Start before booking so Close cannot concurrently Quiet()/Retire() a stream whose Start()
    // has not completed yet.
    for (auto& [id, ds] : created) {
        if (m_closed.load(std::memory_order_acquire)) break;
        ds->Start();
    }
    if (!AdoptDesktops(created)) {
        RC_LOGW("Desktop: session closed while the streams were being started; %zu stopped instead", created.size());
        RetireDesktopStreams(std::move(created));  // quieted here, destroyed off this thread
        return;
    }
}

void ClientSession::RetireObject(std::shared_ptr<void> obj) {
    if (!obj) return;
    // R32 P0-1: the reference travels with the task, so the pool thread is the last holder of the
    // subsystem: a receive/worker/UI thread that fetched it under m_mutex a moment earlier still has
    // its own, and the blocking destructor (three joins for the VR stream) runs where nobody waits
    // for it. The session reference is what keeps m_connection alive for the stream threads that
    // transmit on it. weak_from_this() is empty only from ~ClientSession, where the member itself is
    // the last owner and destroying it here is both correct and unavoidable.
    std::shared_ptr<ClientSession> keepAlive = weak_from_this().lock();
    if (!keepAlive) return;
    if (RetirePool::Global().Post([obj, keepAlive]() mutable {
            obj.reset();
            keepAlive.reset();
        }))
        return;
    obj.reset();  // no thread could be created: clean up here (blocking) rather than leak a live stream
}

void ClientSession::RetireDesktopStreams(std::map<uint8_t, std::shared_ptr<DesktopStream>> old) {
    if (old.empty()) return;
    // Quieted before anyone waits on them: the capture thread stops producing at its current frame,
    // so a monitor stream restarted with the same id below never runs beside the old one
    // (REVIEW_R32_BUG3 P1-C: the old + new dual-stream window is now one frame, not 350 ms).
    // Known boundary of that same restart: a rebuilt stream numbers frames from 0 again (its sender is
    // new), which the headset takes as a rewind - the stream config it is sent resets that stream's
    // reassembler and asks for a keyframe, so the worst case is a dropped frame, not a frozen picture.
    for (auto& [id, ds] : old) ds->Quiet();
    // Holding a reference keeps the connection (and this object) alive while the detached
    // thread joins the streams' capture/encode workers.
    std::shared_ptr<ClientSession> keepAlive = weak_from_this().lock();
    if (!keepAlive) {
        old.clear();  // destructor path: no other owner can outlive us
        return;
    }
    // A shared_ptr wrapper, because a captured std::thread is move-only and a pool task must be copyable.
    auto streams = std::make_shared<std::map<uint8_t, std::shared_ptr<DesktopStream>>>(std::move(old));
    if (RetirePool::Global().Post([streams, keepAlive]() mutable {
            streams->clear();
            keepAlive.reset();
        }))
        return;
    streams->clear();  // thread creation failed: retire them on this thread instead of leaking them
}

// R32 P0-2: an install point only counts while the session is open, and the check has to live in the
// same m_mutex section as the write. Close sets m_closed before it takes m_mutex to swap the slots,
// so either this runs first (and Close then takes the object down with everything else) or it is
// refused here and stopped on the spot. Nothing can be booked in between, and a second Close has
// nothing left to reclaim: the swap and the refuse are the same critical section.
bool ClientSession::AdoptDesktops(const std::map<uint8_t, std::shared_ptr<DesktopStream>>& created) {
    if (m_closed.load(std::memory_order_acquire)) return false;
    std::map<uint8_t, std::shared_ptr<DesktopStream>> replaced;
    {
        std::lock_guard lock(m_mutex);
        if (m_closed.load(std::memory_order_acquire)) return false;
        for (const auto& [id, ds] : created) {
            auto it = m_desktop.find(id);
            if (it != m_desktop.end()) {
                replaced[id] = std::move(it->second);  // hand the prior stream out of the map
                it->second = ds;
            } else {
                m_desktop[id] = ds;
            }
        }
    }
    // A monitor restarted under the same id used to drop its last map reference here, running the
    // (blocking) ~DesktopStream inside m_mutex; quiet and destroy it off the lock instead.
    if (!replaced.empty()) RetireDesktopStreams(std::move(replaced));
    return true;
}

bool ClientSession::AdoptVr(const std::shared_ptr<VrStream>& vr) {
    if (m_closed.load(std::memory_order_acquire)) return false;
    std::lock_guard lock(m_mutex);
    if (m_closed.load(std::memory_order_acquire)) return false;
    m_vr = vr;
    return true;
}

bool ClientSession::AdoptAudio(const std::shared_ptr<AudioStreamer>& audio, const std::shared_ptr<MicPlayer>& mic) {
    if (m_closed.load(std::memory_order_acquire)) return false;
    std::lock_guard lock(m_mutex);
    if (m_closed.load(std::memory_order_acquire)) return false;
    m_audio = audio;
    m_mic = mic;
    return true;
}

std::shared_ptr<VrStream> ClientSession::VrOf() {
    std::lock_guard lock(m_mutex);
    return m_vr;
}

void ClientSession::StopDesktop() {
    std::map<uint8_t, std::shared_ptr<DesktopStream>> old;
    {
        std::lock_guard lock(m_mutex);
        old.swap(m_desktop);
    }
    // Said, so the log shows whether a monitor's encoder was still running next to VR's.
    if (!old.empty()) {
        RC_LOGI("Desktop: stopped %zu monitor stream(s)", old.size());
        input::ReleaseAll();
        RetireDesktopStreams(std::move(old));
    }
}

void ClientSession::StartVr() {
    // R32 P0-1: this runs on the session worker without m_mutex. A copy of the shared_ptr is the
    // promise that the stream cannot be freed under the call below, whatever Close does meanwhile.
    if (auto vr = VrOf()) {
        std::string curState, curProducer, curApp;
        {
            std::lock_guard lock(m_mutex);
            m_decodeBoundSinceNs = 0;
            curState = m_vrState;
            curProducer = m_vrProducer;
            curApp = m_vrApp;
        }
        vr->SetPaused(false);
        vr->RequestKeyframe();
        App::Get().Bridge().SetHeadsetConnected(true);
        if (vr->Running()) {
            {
                std::lock_guard lock(m_mutex);
                m_vrState = "running";
                m_steamVrLaunchNs = 0;
            }
            RC_LOGI("VR state resync on StartVr: state=running (was=%s, producer=%s)",
                    curState.c_str(), curProducer.c_str());
            SendControl({{"type", rc::msg::kVrState}, {"state", "running"}, {"producer", curProducer}, {"app", curApp}});
            App::Get().OnVrStateChanged("running", curProducer, curApp);
        }
        return;
    }
    {
        std::lock_guard lock(m_queueMutex);
        m_restartVr = false;
        if (!m_restartDesktop) m_restartDueNs = 0;
    }
    const Settings pc = SettingsStore::Get().Snapshot();
    ClientCaps caps;
    ClientStreamSettings st;
    rc::VideoCodec codec;
    {
        std::lock_guard lock(m_mutex);
        m_decodeBoundSinceNs = 0;
        m_decodeProfileHoldUntilNs = 0;
        caps = m_caps;
        st = m_settings;
        codec = ChooseCodec(true, pc);
    }
    // Per-eye resolution from the headset's setting, limited by codec/decoder.
    // Internet uploads rarely carry the higher ones: their pixels would only add blur.
    const float picked = st.vrScale > 0 ? std::clamp(st.vrScale, 0.3f, float(kMaxVrScale)) : QualityScale(st.vrQuality);
    const float scale = m_slowPath ? std::min(picked, QualityScale("medium")) : picked;
    double eyeW = caps.recommendedEyeWidth * scale;
    double eyeH = caps.recommendedEyeHeight * scale;
    // Matching SteamVR's resolution: SteamVR is told the headset's own size, applies its
    // resolution setting to it, and the stream takes whatever it then renders at.
    auto& bridge = App::Get().Bridge();
    const bool match = st.matchSteamVr && !m_slowPath;
    uint32_t renderW = 0, renderH = 0, seenW = 0, seenH = 0;
    if (match) {
        renderW = Align(caps.recommendedEyeWidth, 32);
        renderH = Align(caps.recommendedEyeHeight, 32);
        if (bridge.SteamVrEyeSize(seenW, seenH)) {
            eyeW = seenW;
            eyeH = seenH;
        } else {
            eyeW = renderW;  // until SteamVR's first frame
            eyeH = renderH;
        }
        const double most = std::min(kMaxVrScale * caps.recommendedEyeWidth / eyeW, kMaxVrScale * caps.recommendedEyeHeight / eyeH);
        if (most < 1.0) {
            eyeW *= most;
            eyeH *= most;
        }
    }
    m_vrMatchedWidth = seenW;
    m_vrMatchedHeight = seenH;
    m_vrSeenWidth = m_vrSeenHeight = 0;
    const double maxTotalW = std::min<double>(caps.maxDecodeWidth, codec == rc::VideoCodec::H264 ? 4096 : 8192);
    const double maxH = std::min<double>(caps.maxDecodeHeight, codec == rc::VideoCodec::H264 ? 4096 : 8192);
    const double limit = std::min(maxTotalW / (eyeW * 2), maxH / eyeH);
    if (limit < 1.0) {
        eyeW *= limit;
        eyeH *= limit;
    }
    rcvr::DisplayConfig dc{};
    dc.eyeWidth = Align(uint32_t(eyeW), 32);
    dc.eyeHeight = Align(uint32_t(eyeH), 32);
    if (dc.eyeWidth * 2 > maxTotalW && dc.eyeWidth > 32) dc.eyeWidth -= 32;
    if (dc.eyeHeight > maxH && dc.eyeHeight > 32) dc.eyeHeight -= 32;
    const float rate = ResolveVrRefreshRate(st.refreshRate, caps.refreshRates);
    // A82-M2: this fallback was silent - "why is this session encoding at 120 Hz" was
    // undiagnosable from the log (TASK-A82 §1: on a Quest 2 list [60/72/80/90/120] a
    // request of e.g. 85 lands on back() = 120). Readings only: the clamp target
    // (back() = highest, not nearest) is a stage-F judgment (§3 F3) and stays untouched.
    // Fired exactly when rate != st.refreshRate - back() is itself in the list.
    if (rate != st.refreshRate)
        RC_LOGW("Refresh clamp: %.0f Hz requested, not in the device's enumerated list [%s] - the stream "
                "builds at %.0f Hz (the top entry)",
                st.refreshRate, A82RateList(caps.refreshRates).c_str(), rate);
    dc.refreshRate = rate;
    // ROUND18 L3: warn when the requested rate is above the headset's measured
    // decode ceiling at large sizes. Informational only - we deliberately do NOT
    // change the rate or the render size here (that needs a real-device A/B and the
    // user's call). The hint surfaces in this one warning at stream start (and is
    // kept in the caps snapshot for later rebuilds); it is NOT part of the 1 s
    // telemetry - the "rc diag 1s" line carries rate-control stats only.
    if (caps.maxFpsAtMaxRes && rate > float(caps.maxFpsAtMaxRes)) {
        RC_LOGW("Headset decode hint: this device managed about %u fps at large sizes, "
                "stream requests %.0f fps - consider a lower resolution or frame rate",
                caps.maxFpsAtMaxRes, rate);
    }
    // VD-OFFLINE (TASK 2026-11-20 §2.4): an advice line next to the hint - what
    // the ladder would suggest as an encode rate for this device. Advice only:
    // nothing here changes the rate (same deliberate no-op as the warning above).
    if (const float suggest = rc::SuggestStartFps(rate, int(caps.maxFpsAtMaxRes)))
        RC_LOGI("Link policy: device reports about %u fps at large sizes - suggest encoding at %.0f fps instead of %.0f (advice only, not applied this build)",
                caps.maxFpsAtMaxRes, suggest, rate);
    dc.ipd = caps.ipd;
    const float fovOverscan = FovOverscanScale();
    const float fovOverscanH = std::clamp(fovOverscan * FovOverscanHScale(), 1.0f, 1.35f);
    for (int e = 0; e < 2; ++e) {
        dc.fovTan[e][0] = caps.fovTan[e][0] * fovOverscanH;
        dc.fovTan[e][1] = caps.fovTan[e][1] * fovOverscanH;
        dc.fovTan[e][2] = caps.fovTan[e][2] * fovOverscan;
        dc.fovTan[e][3] = caps.fovTan[e][3] * fovOverscan;
    }
    if (fovOverscan > 1.001f || fovOverscanH > 1.001f)
        RC_LOGI("VR stream: experimental FOV overscan H=%.2fx V=%.2fx", fovOverscanH, fovOverscan);
    strncpy_s(dc.headsetModel, m_hello.model.empty() ? "Quest" : m_hello.model.c_str(), _TRUNCATE);
    strncpy_s(dc.headsetSerial, m_hello.deviceId.c_str(), _TRUNCATE);
    dc.renderEyeWidth = renderW;
    dc.renderEyeHeight = renderH;
    // A82-M1: the effective nominal rate joins the resolution line, appended at the END
    // (this line's parser, analyze_dual.py RE_RES, is not end-anchored - checked 2026-11-23).
    // Provenance so the three values need no inference: what the headset requested
    // (st.refreshRate), whether the enumerated list clamped it, and what the stream is
    // actually built at (dc.refreshRate). The AUTO: capability refresh=[...] is the device's
    // SUPPORT LIST and reads exactly like an effective value - that misreading produced the
    // wrong-memory episode in TASK-A82 §1. Readings only.
    RC_LOGI("VR stream: %ux%u per eye%s, %.0f Hz requested, effective %.0f Hz (%s)", dc.eyeWidth, dc.eyeHeight,
            !match ? "" : seenW ? (", SteamVR renders " + std::to_string(seenW) + "x" + std::to_string(seenH)).c_str()
                                : ", following SteamVR's resolution once it renders",
            st.refreshRate, dc.refreshRate,
            rate != st.refreshRate ? "clamped: the request is not in the device's list"
                                   : "as requested, present in the device's list");
    // A80-M1: the same shapes at the announce point, before the bridge has anything to
    // follow. Readings only - dc is already fully built above and is not touched here.
    {
        const std::string fov0 = A80FovShape(dc.fovTan[0]);
        const std::string fov1 = A80FovShape(dc.fovTan[1]);
        RC_LOGI("A80-M1 geometry: announced %ux%u per eye aspect %.9g | fovTan e0 [%s] | fovTan e1 [%s]"
                " | ipd %.9g model '%s' serial '%s' matchSteamVr %d renderEye %ux%u",
                dc.eyeWidth, dc.eyeHeight, double(dc.eyeWidth) / double(dc.eyeHeight), fov0.c_str(), fov1.c_str(),
                dc.ipd, dc.headsetModel, dc.headsetSerial, match ? 1 : 0, dc.renderEyeWidth, dc.renderEyeHeight);
    }

    int autoscalePct = 100;
    if (pc.l7Autoscale || pc.encodeScalePct == 0) {
        std::lock_guard lock(m_mutex);
        autoscalePct = m_autoscale.Pct();
    }
    const Settings eff = EffectiveSettings(pc);
    const VrStreamBuild vrBuild = BuildVrStreamConfigGuarded(eff, st, codec, m_slowPath, match, autoscalePct,
                                                            dc.eyeWidth, dc.eyeHeight, rate, App::Get().Caps(), caps);
    VrStreamConfig cfg = vrBuild.cfg;
    const ResolvedCodec vrSafe = ResolveCodecForCaps(cfg.codec, cfg.tenBit, App::Get().Caps(), caps.hevc, caps.av1);
    if (vrSafe.downgraded) {
        RC_LOGW("VR stream: %s%s unsupported by GPU/headset; falling back to %s%s", CodecName(cfg.codec),
                cfg.tenBit ? " 10-bit" : "", CodecName(vrSafe.codec), vrSafe.tenBit ? " 10-bit" : "");
        cfg.codec = vrSafe.codec;
        cfg.tenBit = vrSafe.tenBit;
    }
    RC_LOGI("VR stream: encoder backend=%s codec=%s%s", App::Get().Caps().backend.c_str(), CodecName(cfg.codec),
            cfg.tenBit ? " 10-bit" : "");

    if (m_closed.load(std::memory_order_acquire)) return;
    bool needsRestart = false;
    if (!bridge.Configure(dc, cfg.tenBit, needsRestart)) {
        RC_LOGE("VR bridge: failed to apply the headset display configuration");
        NotifyVrState("error", "steamvr", "", "SteamVR display setup failed.", "notice.vrError");
        return;
    }
    // Restored: this line was lost in the uncommitted refactor of this file. Without it
    // headsetConnected never becomes 1, so the driver never sees the streamer as streaming
    // (and cannot block SteamVR standby while the headset is in VR).
    bridge.SetHeadsetConnected(true);
    if (m_closed.load(std::memory_order_acquire)) {
        // Close() latched while this worker was inside Configure (wedged worker retired past
        // Close's wait): a real disconnect has taken the bridge down, and a closed session must
        // not keep building or leave headsetConnected stuck at 1.
        if (!m_replaced.load(std::memory_order_relaxed)) bridge.SetHeadsetConnected(false);
        return;
    }
    if (vrBuild.h264WidthFallback) {
        RC_LOGW("H264 unsupported at %upx, falling back to HEVC", vrBuild.h264RejectedWidth);
        // A19 audit #4: the headset saw the codec change in its stats but never the
        // reason (the PC page's #codecHint only covers the PC). Same notice channel
        // as the restart-SteamVR message below.
        SendControl({{"type", rc::msg::kNotice},
                     {"level", "warning"},
                     {"key", "notice.h264FallbackHevc"},
                     {"text", "H.264 does not support this picture size; the stream switched to HEVC."}});
    }
    const uint32_t codedEyeW = vrBuild.codedEyeWidth;
    const uint32_t codedEyeH = vrBuild.codedEyeHeight;
    const bool externalEyes = pc.externalEyeTracking;
    // Task 4.2 fix: the foveation switches master the feature; external eye tracking
    // only supplies gaze coordinates (see stream_config.h).
    const bool effectiveFoveate = st.gazeFoveation || pc.foveatedEncoding;
    if (effectiveFoveate) {
        const char* gazeSource = externalEyes       ? "where the eyes look (external OSC)"
                                 : st.eyesTracked ? "where the eyes look"
                                                  : "at the lens centre";
        // Task 4.2b: the periphery is whatever the config actually built with (already
        // decode-budget capped); the requested value shows what the budget trimmed.
        // (There is no "scaled frame pauses foveation" state anymore: the scale is
        // pinned to 1.0 whenever foveation is on, so this is the only foveated log.)
        RC_LOGI("VR stream: foveated %s, encoding %ux%u per eye (scaled from %ux%u, fovea %.2f, periphery %.2f, requested %.2f)",
                gazeSource,
                codedEyeW, codedEyeH, cfg.foveatedEyeWidth, cfg.foveatedEyeHeight, cfg.foveaSize,
                cfg.foveaPeriphery, cfg.foveaPeripheryRequested);
    }
    const char* profileName = cfg.profile == rc::StreamProfile::LowLatency ? "latency-first"
                              : cfg.profile == rc::StreamProfile::Quality  ? "quality-first"
                                                                           : "balanced";
    const uint32_t profileMinQp = rc::ProfileParams(cfg.profile).minQp;
    const std::string qpText = profileMinQp ? std::to_string(profileMinQp) : std::string("off");
    // "capped VBR" used to be hardcoded while the encoder actually ran CBR when the
    // quality profile's switch asked for it - a log that lied about the rate control.
    RC_LOGI("VR stream: %s bitrate, %s, ceiling %u kbps, %s (QP floor %s)%s",
            cfg.adaptive ? "adaptive" : "fixed", profileName, cfg.bitrateKbps,
            cfg.cappedVbr ? "capped VBR" : "CBR",
            cfg.cappedVbr ? qpText.c_str() : "n/a",
            cfg.startBitrateKbps ? (", starting at " + std::to_string(cfg.startBitrateKbps) + " kbps").c_str() : "");
    RC_LOGI("VR stream: encode scale %.2f of render size", cfg.encodeScale);

    std::weak_ptr<ClientSession> weak = shared_from_this();
    const uint64_t epoch = m_vrEpoch.load(std::memory_order_acquire);
    auto vr = std::make_shared<VrStream>(m_connection.get(), &bridge, cfg,
                                         [weak, epoch](const std::string& state, const std::string& producer,
                                                       const std::string& app) {
                                             if (auto self = weak.lock()) {
                                                 if (self->m_vrEpoch.load(std::memory_order_acquire) != epoch) return;
                                                 self->NotifyVrState(state, producer, app);
                                             }
                                         });
    json vrStream = {{"streamId", rc::kVrStreamId},
                     {"eyeWidth", cfg.eyeWidth},
                     {"eyeHeight", cfg.eyeHeight},
                     // ROUND18 L2-FIX2: the size the encoder actually produced, so the
                     // headset builds its AImageReader for the real frame. These are
                     // PER-EYE sizes: the headset does codedWidth x2 for the full width
                     // (same as it does for foveation.eyeWidth), then Init(full, height).
                     {"codedWidth", codedEyeW},
                     {"codedHeight", codedEyeH},
                     {"fps", cfg.fps},
                     {"codec", int(cfg.codec)},
                     {"tenBit", cfg.tenBit}};
    // See rc::VrFoveationMetadata. Sizes are the SCALED per-eye encode size: the
    // headset derives density s from these, so they must match what foveator.Init
    // in vr_stream.cpp used (both come from ScaledEncodeSize).
    if (cfg.foveatedEyeWidth)
        vrStream["foveation"] = {{"eyeWidth", codedEyeW}, {"eyeHeight", codedEyeH}, {"size", cfg.foveaSize}};
    if (m_closed.load(std::memory_order_acquire)) {
        RC_LOGW("VR: session closed while the stream was being built; the stream is dropped instead");
        if (!m_replaced.load(std::memory_order_relaxed)) bridge.SetHeadsetConnected(false);
        return;
    }
    SendControl({{"type", rc::msg::kStreamConfig}, {"kind", "vr"}, {"streams", json::array({vrStream})}});
    // Start before booking so Close cannot concurrently Quiet()/Retire() a stream whose Start()
    // has not completed yet, and receive/UI threads cannot touch m_vr mid-Start.
    vr->Start();
    if (!AdoptVr(vr)) {
        RC_LOGW("VR: session closed while the stream was being started; the stream is stopped instead");
        vr->Quiet();
        Retire(std::move(vr));
        if (!m_replaced.load(std::memory_order_relaxed)) bridge.SetHeadsetConnected(false);
        return;
    }
    if (needsRestart) {
        SendControl({{"type", rc::msg::kNotice},
                     {"level", "warning"},
                     {"action", "vr.restartSteamVR"},
                     {"key", "notice.restartSteamVR"},
                     {"text", "Restart SteamVR to use the new resolution."}});
    }
}

// Matching SteamVR's resolution: once SteamVR renders at another size (its resolution setting
// changed, or a game has its own) and stays there, the stream restarts at it.
//
// A restart is expensive: the encoder, the shared textures (SteamVR waits for the driver to
// reopen them, and the game with it) and the headset's decoder all start over, and the
// picture stops until the next keyframe arrives. A game that changes its size as it goes
// (dynamic resolution, or several sizes while it loads) used to restart the stream every
// couple of seconds: an endless freeze, with the game's audio breaking up on the PC. So a
// size has to differ by more than a few percent and hold for 3 s, and the stream follows
// at most every 20 s; in between it keeps scaling what SteamVR renders.
void ClientSession::FollowSteamVrResolution() {
    bool match;
    {
        std::lock_guard lock(m_mutex);
        match = m_settings.matchSteamVr && !m_slowPath && m_vr;
    }
    uint32_t w = 0, h = 0;
    if (!match || !App::Get().Bridge().SteamVrEyeSize(w, h)) return;
    const auto similar = [](uint32_t a, uint32_t b) {
        const uint32_t d = a > b ? a - b : b - a;
        return d <= std::max<uint32_t>(16, std::max(a, b) / 20);
    };
    if (similar(w, m_vrMatchedWidth) && similar(h, m_vrMatchedHeight)) {
        m_vrSeenWidth = m_vrSeenHeight = 0;
        m_vrSeenTicks = 0;
        return;
    }
    if (!similar(w, m_vrSeenWidth) || !similar(h, m_vrSeenHeight)) {
        m_vrSeenWidth = w;
        m_vrSeenHeight = h;
        m_vrSeenTicks = 0;
        return;
    }
    constexpr int kHoldTicks = 3;                          // ticks are 1 s apart
    constexpr int64_t kMinFollowNs = 20'000'000'000LL;  // between restarts
    if (++m_vrSeenTicks < kHoldTicks) return;
    const int64_t now = rc::NowNs();
    if (m_vrFollowedNs && now - m_vrFollowedNs < kMinFollowNs) return;
    m_vrFollowedNs = now;
    RC_LOGI("SteamVR now renders %ux%u per eye; restarting the VR stream at that size", w, h);
    RestartVr();
}

// A new VR stream with the current settings. One the headset had paused (it is on the
// desktop) stays paused: restarting is no reason to start sending VR video again.
void ClientSession::RestartVr() {
    // R32 P0-1: unlocked worker thread - read the slot through VrOf(), and re-read it after the
    // restart instead of trusting a pointer that StopVr has already retired.
    bool paused = false;
    if (auto old = VrOf()) paused = old->Paused();
    StopVr();
    StartVr();
    if (paused) {
        if (auto fresh = VrOf()) fresh->SetPaused(true);
    }
}

void ClientSession::StopVr() {
    std::shared_ptr<VrStream> old;
    {
        std::lock_guard lock(m_mutex);
        old.swap(m_vr);
        m_decodeBoundSinceNs = 0;
        m_decodeProfileHoldUntilNs = 0;
        m_lastFramesLostSent = 0;
    }
    if (!old) return;
    // R32 P0-3: Quiet is synchronous (flags + wake-ups only), the joins move to the retire pool.
    // They used to run on this thread - the session worker - so a VR pool thread stuck inside the
    // SteamVR runtime stalled every queued message (input included) until it returned.
    old->Quiet();
    m_vrEpoch.fetch_add(1, std::memory_order_acq_rel);
    Retire(std::move(old));
}

void ClientSession::LaunchSteamVr() {
    if (!steamvr::SteamVrPath()) {
        NotifyVrState("error", "steamvr", "", "SteamVR is not installed on this PC.", "notice.steamVrNotInstalled");
        return;
    }
    if (SettingsStore::Get().Snapshot().autoRegisterSteamVrDriver) steamvr::RegisterDriver();
    StartVr();
    // StartVr reports its own failure (display setup, or the session closing). Do not
    // launch SteamVR or replace that error with "launching".
    if (m_closed.load(std::memory_order_acquire) || !VrOf()) return;
    // Already streaming, for example when coming back from the desktop: the stream reports
    // only changes, so nothing would ever take the state back from "launching".
    // R32 P0-1: the slot is read under m_mutex - this thread holds no lock around it.
    if (auto stream = VrOf()) {
        if (stream->Running()) {
            std::string curProducer, curApp;
            {
                std::lock_guard lock(m_mutex);
                m_vrState = "running";
                m_steamVrLaunchNs = 0;
                curProducer = m_vrProducer;
                curApp = m_vrApp;
            }
            stream->RequestKeyframe();
            SendControl({{"type", rc::msg::kVrState}, {"state", "running"}, {"producer", curProducer}, {"app", curApp}});
            App::Get().OnVrStateChanged("running", curProducer, curApp);
            return;
        }
    }
    bool arm = true;
    {
        std::lock_guard lock(m_mutex);
        // Re-check the live stream state under m_mutex: a stale m_vrState == "running"
        // (StopVr does not reset it) must not skip arming the launch timeout.
        if (m_vr && m_vr->Running()) arm = false;
        else m_steamVrLaunchNs = rc::NowNs();
    }
    if (arm) NotifyVrState("launching", "steamvr", "");
    if (auto stream = VrOf()) stream->RequestKeyframe();
    if (!steamvr::IsRunning()) {
        steamvr::Launch();
    } else if (App::Get().Bridge().ActiveProducer() != rcvr::ProducerKind::SteamVR) {
        // SteamVR is running without our HMD (started before the headset connected
        // or with another driver): restart so it picks up RinCast.
        steamvr::Restart();
    }
}

void ClientSession::NotifyVrState(const std::string& state, const std::string& producer, const std::string& app,
                                  const std::string& error, const std::string& errorKey) {
    // While SteamVR is starting, "waiting" means "still launching" to the headset.
    std::string effective = state;
    std::string prevState;
    {
        std::lock_guard lock(m_mutex);
        if (state == "running") m_steamVrLaunchNs = 0;
        if (state == "launching" && (m_steamVrLaunchNs == 0 || (m_vr && m_vr->Running()))) {
            // A "launching" that lands after the launch already resolved (stream running, or the
            // "running" callback cleared the launch marker meanwhile) must not walk the state back.
            m_steamVrLaunchNs = 0;
            return;
        }
        if (state == "waiting" && m_steamVrLaunchNs) effective = "launching";
        if (m_vrState == effective && m_vrProducer == producer && m_vrApp == app && error.empty() && errorKey.empty()) return;
        prevState = m_vrState;
        m_vrState = effective;
        m_vrProducer = producer;
        m_vrApp = app;
    }
    RC_LOGI("VR state: %s -> %s (raw=%s, producer=%s)", prevState.c_str(), effective.c_str(), state.c_str(),
            producer.c_str());
    json msg{{"type", rc::msg::kVrState}, {"state", effective}, {"producer", producer}, {"app", app}};
    if (!error.empty()) msg["error"] = error;
    if (!errorKey.empty()) msg["errorKey"] = errorKey;
    SendControl(msg);
    App::Get().OnVrStateChanged(effective, producer, app);
}

void ClientSession::UpdateAudio() {
    const Settings pc = SettingsStore::Get().Snapshot();
    ClientStreamSettings st = StreamSettings();
    const auto route = audio::ResolveRoute(pc.audioDevices);
    const bool streamAudio = pc.streamAudio && st.streamAudio;
    const bool mic = pc.micPassthrough && st.micPassthrough && route.micFeed;

    std::shared_ptr<AudioStreamer> oldAudio;
    std::shared_ptr<MicPlayer> oldMic;
    {
        std::lock_guard lock(m_mutex);
        oldAudio.swap(m_audio);
        oldMic.swap(m_mic);
    }
    // R32 P0-1/P0-3: both destructors join a WASAPI thread. Retiring them keeps that join off the
    // session worker - a device the driver is holding can take seconds there, and the whole message
    // queue (input included) waits with it.
    Retire(std::move(oldAudio));
    Retire(std::move(oldMic));
    audio::RestoreDefaults();

    // "Also play on this PC" keeps the user's speakers: capture the default device instead.
    const wchar_t* speaker = pc.playOnPcToo ? nullptr : route.speaker;
    RC_LOGI("Audio (%s): speaker %s, microphone %s", pc.audioDevices.c_str(),
            speaker ? Narrow(speaker).c_str() : "default device",
            mic ? Narrow(route.mic).c_str() : "off");

    std::shared_ptr<AudioStreamer> a;
    std::shared_ptr<MicPlayer> mp;
    if (streamAudio) {
        a = std::make_shared<AudioStreamer>();
        a->Start(m_connection.get(), speaker, m_slowPath ? 96000 : 192000);
    }
    if (mic) {
        mp = std::make_shared<MicPlayer>();
        mp->Start(route.micFeed, route.mic);
    }
    // R32 P0-2: an audio update that finishes after Close is refused, and the pair is retired instead
    // of being booked into slots nobody will ever empty a second time.
    if (!AdoptAudio(a, mp)) {
        RC_LOGW("Audio: session closed while the streamers were being built; they are dropped instead");
        Retire(std::move(mp));
        Retire(std::move(a));
        return;
    }
    // R32 P0-2: the system-default write moves to the end, after the slots are booked. It used to run
    // before them, which left a window in which a late update pointed the user's speakers at a
    // virtual cable for a session Close had already torn down - the "no sound after disconnecting"
    // symptom. Booking is the authoritative gate (AdoptAudio re-checks m_closed under m_mutex), and
    // Close latches m_closed before it takes m_mutex, so if the closer is already past its latch this
    // read sees it and skips: its own RestoreDefaults runs later still, and it wins either way. The
    // capture devices above are picked by id, so switching late cannot change what is being streamed.
    if (pc.switchDefaultAudio && !m_closed.load(std::memory_order_acquire))
        audio::SwitchDefaults(route, streamAudio && speaker, mic, &m_closed);
}

json ClientSession::StatusJson() {
    // Before taking m_mutex: the store mutex is held across a settings file write by any
    // concurrent Update(), and m_mutex must never wait behind that disk I/O.
    const Settings pcStatus = SettingsStore::Get().Snapshot();
    json j{{"deviceId", m_hello.deviceId},
           {"deviceName", m_hello.deviceName},
           {"model", m_hello.model},
           {"address", m_connection->Remote().IpString()},
           {"remote", m_remote},
           {"vpn", m_vpn},
           // A Quest on a USB cable reaches the PC by IPv6 link-local only.
           {"usb", m_connection->Remote().IsLinkLocalV6()},
           {"connectedSeconds", (rc::NowNs() - m_connectedAtNs) / 1'000'000'000LL},
           {"rttMs", m_connection->Stats().rttMs}};
    std::lock_guard lock(m_mutex);
    // What the headset chose itself, which goes before this PC's settings.
    j["headsetBitrateMbps"] = m_settings.vrBitrateMbps;
    j["headsetCodec"] = m_settings.codec;
    // Headset values take control only for keys this PC has not claimed. Effective
    // foveation is independent picture state and never implies ownership.
    j["headsetGazeFoveation"] = m_settings.gazeFoveation;
    j["headsetFoveaSize"] = m_settings.foveaSize;
    j["headsetFoveaPeriphery"] = m_settings.foveaPeriphery;
    j["headsetOwnsFoveaSize"] = !m_ownedSettings.count("foveaSize");
    j["headsetOwnsFoveaPeriphery"] = !m_ownedSettings.count("foveaPeriphery");
    j["headsetFoveaEffective"] = m_vr && m_vr->Config().foveatedEyeWidth > 0 && m_vr->Config().foveatedEyeHeight > 0;
    // A19 audit #14 (the read-only tier, no control): frame generation is owned by
    // the headset - the page shows its state next to the other headset-owned picks.
    j["headsetFrameGeneration"] = m_settings.frameGeneration;
    // Read-only hints so the page can grey out CBR, which the encoder ignores when
    // the headset follows SteamVR's resolution or the link is remote/slow.
    j["matchSteamVr"] = m_settings.matchSteamVr;
    j["slowPath"] = m_slowPath;
    j["vrState"] = m_vrState;
    j["vrProducer"] = m_vrProducer;
    j["vrApp"] = m_vrApp;
    if (m_vr) {
        auto s = m_vr->Stats();
        const auto& c = m_vr->Config();
        j["vr"] = {{"fps", s.fps}, {"encodeMs", s.encodeMs}, {"mbps", s.mbps}, {"bitrateKbps", s.bitrateKbps},
                   {"codec", CodecName(c.codec)}, {"eyeWidth", c.eyeWidth}, {"eyeHeight", c.eyeHeight},
                   {"refreshRate", c.fps}, {"latencyMs", s.clientLatencyMs}, {"decodeMs", s.clientDecodeMs},
                   {"qp", s.qp}, {"encWidth", s.encWidth}, {"encHeight", s.encHeight},
                   {"gameFps", s.gameFps}, {"encFps", s.encFps}, {"droppedFps", s.droppedFps}};
        // A19 audit #2: paused stream (headset on the desktop / in a menu) - the
        // numbers above froze. Additive key; the page stops the poor counts and the
        // trouble card while it is set, and reads the numbers as live again without it.
        if (m_vr->Paused()) j["vr"]["paused"] = true;
        // ROUND19 T3: read-only ladder level for the page (null when the switch is off, or
        // when a fixed foveation encode scale keeps the ladder from driving VR).
        // The snapshot was taken before m_mutex: re-locking the store inside this block
        // (or m_mutex itself) on the same thread throws resource_deadlock_would_occur.
        j["vr"]["autoscaleLevel"] = (pcStatus.l7Autoscale && !j["headsetFoveaEffective"].get<bool>())
                                        ? json(m_autoscale.Pct())
                                        : json(nullptr);
    }
    json desk = json::array();
    for (auto& [id, d] : m_desktop) {
        auto s = d->Stats();
        desk.push_back({{"name", d->Monitor().name}, {"fps", s.fps}, {"mbps", s.mbps}});
    }
    j["desktop"] = desk;
    j["client"] = m_clientStats;
    return j;
}

}  // namespace rcs
