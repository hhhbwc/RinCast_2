// Application root: owns the long-lived services and mediates between them
// and the UI.
#pragma once

#include <atomic>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "net/firewall.h"
#include "cloud/cloud_client.h"
#include "encode/encoder.h"
#include "games/game_library.h"
#include "gpu.h"
#include "net/stream_server.h"
#include "util.h"
#include "vr/osc_eye_receiver.h"
#include "vr/playspace_hotkey.h"
#include "vr/vr_bridge_host.h"

namespace rcs {

class ClientSession;

struct ScreenshotEntry {
    std::string name;
    std::string path;
    int64_t when = 0;  // file-clock ticks, ordering only
};

class App {
   public:
    static App& Get();

    bool Init();
    void Shutdown();

    // Services
    StreamServer& Server() { return m_server; }
    VrBridgeHost& Bridge() { return m_bridge; }
    CloudClient& Cloud() { return m_cloud; }
    GameLibrary& Games() { return m_games; }
    const GpuInfo& Gpu() const { return m_gpu; }
    const EncoderCaps& Caps() const { return m_caps; }
    bool OscEyeActive() const { return m_oscEye.Status().active; }
    std::string Version() const;
    void SetSupervised(bool on) { m_supervised = on; }
    bool Supervised() const { return m_supervised; }

    // Recent headset screenshots, newest first (the General page's card).
    void ScanScreenshots();  // what's already in the folder, at startup
    void AddScreenshot(const std::string& path);
    json ScreenshotsJson() const;

    // Events from services (any thread)
    void OnSessionStarted(ClientSession* session);
    void OnSessionEnded(ClientSession* session, const std::string& reason);
    void OnVrStateChanged(const std::string& state, const std::string& producer, const std::string& app);

    // UI bridge. The sink posts JSON to the web UI (marshalled to the UI thread).
    using UiSink = std::function<void(const std::string& json)>;
    void SetUiSink(UiSink sink);
    void HandleUiMessage(const std::string& text);  // from the web UI (UI thread)
    void PushUi(const json& message);
    json StateJson();
    void Tick();  // ~1 Hz from the UI thread
    // The Audio page's level meters: about 20 read-outs a second, and only while that page
    // is open during a stream.
    void SetAudioMeterWanted(bool wanted);
    // The cached firewall status, as the web UI's health() reads it. Public because
    // the session's server.info diagnosis short code (A19 audit #10) derives from
    // the same facts.
    json FirewallJson();

    // Requests the window to show itself (approval prompts).
    std::function<void()> ShowWindowRequest;
    // Requests a graceful quit (elevation handoff).
    std::function<void()> QuitRequest;

    // Opens the native folder picker (main.cpp owns the window). Returns the picked
    // path, or "" when cancelled.
    std::function<std::string(const std::string&)> FolderPicker;

   private:
    // Settings as the UI should show them: saved values plus the headset-owned
    // overrides actually in effect. Shared by StateJson and the setSettings reply
    // so both paths show the same thing.
    json SettingsForUi();
    std::string ApplySettingSideEffects(const json& changed);  // what went wrong, if anything
    void RunAsync(std::function<void()> fn);

    StreamServer m_server;
    VrBridgeHost m_bridge;
    PlayspaceHotkey m_playspaceHotkey;
    OscEyeReceiver m_oscEye;
    CloudClient m_cloud;
    std::mutex m_firewallMutex;
    firewall::Status m_firewall;
    std::atomic<bool> m_firewallChecking{false};
    int m_firewallTicks = 0;
    bool m_lastInputBlocked = false;
    bool m_lastCaptureHostConnected = false;
    bool m_sleepPrevented = false;
    bool m_supervised = false;
    void CheckFirewall();
    void UpdateAudioMeter();
    void AudioMeterLoop();
    bool ShuttingDown();
    mutable std::mutex m_screenshotsMutex;
    std::vector<ScreenshotEntry> m_screenshots;
    GameLibrary m_games;
    GpuInfo m_gpu;
    EncoderCaps m_caps;

    std::mutex m_uiMutex;
    UiSink m_uiSink;
    json m_pendingApproval;
    std::atomic<bool> m_streaming{false};
    // m_audioMeterWanted and m_audioMeterThread are guarded by m_audioMeterMutex.
    std::mutex m_audioMeterMutex;
    bool m_audioMeterWanted = false;
    std::atomic<bool> m_audioMeterStop{false};
    std::thread m_audioMeterThread;
    struct AsyncTask {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> done;
    };
    std::mutex m_asyncMutex;
    bool m_shuttingDown = false;
    std::vector<AsyncTask> m_asyncThreads;
    std::atomic<bool> m_installingSteamAudio{false};
    std::mutex m_eventMutex;
    std::vector<json> m_recentEvents;
    std::set<std::string> m_noRemember;  // approved once without "remember"
    // A19 audit #13: devices whose approval the PC just granted. There is no session
    // to the asking device yet (it is only polling Hello), so the answer rides the
    // session that starts right after - OnSessionStarted sends the notice once.
    std::set<std::string> m_approvedNotice;
};

}  // namespace rcs
