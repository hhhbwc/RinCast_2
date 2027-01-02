// RinCast headset application.
#pragma once

#include <atomic>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <atomic>
#include <thread>
#include <string>
#include <thread>
#include <vector>

#include "../gfx/scene.h"
#include "../gfx/hand_renderer.h"
#include "../gfx/sky.h"
#include "../gfx/ui_renderer.h"
#include "../media/audio.h"
#include "../media/music.h"
#include "../media/video_decoder.h"
#include "../net/cloud.h"
#include "../net/stream_client.h"
#include "../platform/assets.h"
#include "../platform/jni_bridge.h"
#include "../ui/window.h"
#include "../headsets/headset.h"
#include "../input/desktop_mouse_logic.h"
#include "../keyboard/keyboard.h"
#include "../xr/xr_context.h"
#ifdef RINCAST_PICO_LEGACY
#include "../xr/pico_legacy_backend.h"
#endif
#include "../xr/xr_input.h"
#include "reconnect_policy.h"
#include "update_check_logic.h"
#include "../xr/thumbstick_deadzone.h"
#include "rc/frame_generation.h"
#include "rc/link_policy.h"
#include "rc/motion_field.h"
#include "rc/percentile.h"
#include "latency.h"
#include "settings.h"

struct android_app;

namespace rv {

#ifdef RINCAST_PICO_LEGACY
using XrBackendType = PicoLegacyBackend;
#else
using XrBackendType = XrContext;
#endif

enum class Mode { Home, Connecting, Desktop, LaunchingVr, Vr };

struct MonitorInfo {
    std::string id;
    std::string name;
    int index = 0;
    int width = 0, height = 0;
    bool primary = false;
};

struct DesktopStreamInfo {
    uint8_t streamId = 0;
    std::string monitorId;
    std::string name;
    int width = 0, height = 0;
    rc::VideoCodec codec = rc::VideoCodec::HEVC;
    float fps = 60;
    bool primary = false;
};

struct GameInfo {
    std::string id;
    std::string name;
    bool hasImage = false;
    Texture image;
    bool imageRequested = false;
};

struct Notice {
    std::string text;
    std::string level;    // info | warning | error
    std::string action;   // optional control message to send when tapped
    float age = 0;
    float life = 6;       // seconds on screen
};

class App {
   public:
    explicit App(android_app* androidApp);
    ~App();
    void Run();

    // ---- used by the UI builders (screens.cpp) ----
    HeadsetSettings& Settings() { return m_settings; }
    // A20 编译修正 (TASK-OPLOGIC-FIX-HMD-2026-11-22): read-only callers on a const App —
    // the stats panel's frame-generation row (screens.cpp FrameGenStatus) — need this
    // overload; mutable call sites keep binding to the non-const one above.
    const HeadsetSettings& Settings() const { return m_settings; }
    kb::Keyboard& Kb() { return m_keyboard; }
    bool SaveSettings();
    void ApplyStreamSettings();      // pushes streaming settings to the PC
    bool ApplyPcSettings(const nlohmann::json& serverInfo, bool persist = true);  // PC 推来的可同步设置，本地回填不回传
    bool PrepareSettingsSyncForPc(const std::string& serverId,
                                  std::function<bool(HeadsetSettings&)> mutateSettings = {});
    bool ApplyServerInfo(const nlohmann::json& serverInfo);
    void RestoreSettingsSyncState();
    void MarkLocalSyncedSettings();
    void ApplyAudioRuntimeFromSettings();
    Mode CurrentMode() const { return m_mode; }
    Discovery& Lan() { return m_discovery; }
    Cloud& Account() { return m_cloud; }
    StreamClient& Client() { return m_client; }
    XrBackendType& Xr() { return m_xr; }
#ifdef RINCAST_PICO_LEGACY
    void OnLegacyWindowInit(ANativeWindow* w) { m_xr.AttachWindowSurface(w); }
    void OnLegacyWindowTerm() { m_xr.DetachWindowSurface(); }
    void OnLegacyForeground(bool fg) { m_xr.SetForeground(fg); }
#endif
    void SetDecoderWatchdogSuspended(bool suspended);
    Headset& Device() { return *m_headset; }
    XrInput& Input() { return m_input; }
    void StartStickCalibration();
    void CancelStickCalibration();
    bool StickCalibrationActive() const;
    bool StickCalibrationActive(int hand) const;
    float StickCalibrationProgress() const;
    float StickCalibrationProgress(int hand) const;
    // Foveated encoding can follow the eyes.
    bool GazeSupported() { return m_headset->GazeSupported(m_xr) || m_input.GazeSupported(); }

    void ConnectLan(const DiscoveredPc& pc);
    void ConnectCloud(const CloudPc& pc);
    void Disconnect();  // requests a disconnect; handled at the start of the next frame
    void LaunchSteamVr();
    // Asks the PC to close SteamVR. Only offered once it is running, from the desktop menu.
    void StopSteamVr();
    void LaunchGame(const std::string& id);
    void ExitVr(bool byUser = false);
    void StartScreenshotWatch();
    bool SendScreenshot(const std::string& path, const std::string& name);
    void Recenter();
    // Where the keyboard opens: in front of the eyes, and under the desktop window when it is up.
    // Returns the pose; callers write it to the keyboard window.
    Pose PlaceKeyboard();
    // Puts the keyboard where the user last left it, or under the desktop the first time.
    // A remembered pose that is off the current gaze - over 45 deg horizontally, over 25 deg
    // vertically, the two limits being deliberately unequal because down is the direction neither
    // the hands nor the lap cover - or further than 2.5 m from the head, is skipped in favour of a
    // fresh placement, without clearing the memory (app/keyboard_summon_logic.h).
    void PlaceOrRestoreKeyboard(Window* keyboard);
    // Shows the keyboard right in front of the eyes wherever it was, and keeps the remembered
    // pose for the usual save-on-drag / save-on-hide paths to update. Usable in Desktop and VR.
    void PullKeyboardToView();
    // Shared keyboard-entry routing: summon the PC touch keyboard when it is preferred and the
    // link is up, otherwise the built-in 3D keyboard. Every UI entry goes through this so none
    // bypasses the usePcKeyboard preference the controller/hand summon already honors.
    void SummonKeyboard();
    void SaveKeyboardPose();
    void ClearKeyboardPose();
    // Applies the curve and distance settings to the screens where they are now.
    void UpdateScreenShape(float previousDistance);
    void PullPanelsInFrontOfMonitors();
    // "Reset screen layout": clears the remembered per-screen arrangement, restores the three
    // placement defaults, relayouts to the default arc (which levels any stale tilt) and pulls the
    // panels back in front of the monitors. Callers own the settings save.
    void ResetDesktopLayout();
    void RememberDesktopDragPoses();
    void BeginDesktopDragLink(const Window* anchor);
    void ApplyDesktopDragLink(const Window* anchor);
    void SaveDesktopLayout(const Window* monitor);
    // Why the last connection failed, until retried or dismissed. While the connection is
    // being retried by itself, Reconnecting() is true.
    const std::string& ConnectionProblem() const { return m_problem; }
    bool Reconnecting() const {
        return rc::ReconnectActive(m_retryUntil, m_time, m_reconnectAutoConnecting && m_mode == Mode::Connecting);
    }
    int ReconnectAttempt() const { return m_retryAttempt; }
    float GamesRequestedAgo() const { return m_time - m_gamesRequestedAt; }
    bool GamesAnswered() const { return m_gamesAnswered; }
    float Time() const { return m_time; }
    bool CanRetry() const { return m_haveLast; }
    void RetryConnection();
    void DismissProblem() {
        m_problem.clear();
        rc::ReconnectCancel(m_retryUntil, m_reconnectAutoConnecting);
    }
    void SetManualPc(const std::string& address);
    float TimeOnHomeWithoutPcs(bool noPcs);
    void ApplyAccessibility();
    void CheckForUpdate();
    void OpenUpdatePage();
    int UpdateState() const { return m_updateState.load(std::memory_order_acquire); }
    std::string UpdateTag() const;
    void ToggleWindow(const std::string& id, bool show);
    void ToggleWindow(const std::string& id);
    bool IsVisible(const std::string& id);
    void ShowMonitors(bool show);
    bool MonitorsVisible() const { return m_monitorsVisible; }
    void SendKey(uint16_t vk, bool down);
    void TogglePcKeyboard();
    void SendText(const std::string& text);
    void PostNotice(const std::string& text, const std::string& level = "info", const std::string& action = {});
    void DismissNotice();
    void RunAction(const std::string& action);

    const json& ServerInfo() const { return m_serverInfo; }
    const json& ServerStats() const { return m_serverStats; }
    std::vector<GameInfo>& Games() { return m_games; }
    void RequestGames();
    void RequestGameImage(GameInfo& g);
    const std::vector<MonitorInfo>& Monitors() const { return m_monitors; }
    std::string VrStateText() const;
    bool VrRunning() const { return m_vrState == "running"; }
    std::string CompatibilityDiagnostic() const;
    const std::deque<Notice>& Notices() const { return m_notices; }
    struct Stats {
        double fps = 0, generatedFps = 0, generatedRejectedFps = 0, latencyMs = 0, decodeMs = 0, mbps = 0, rttMs = 0;
        double targetKbps = 0, pcEncodeMs = 0;  // PC side: the bitrate it aims at, and its encode time
        int pcFramesLost = 0;
        std::string codec;
        int width = 0, height = 0;
        double stageMs[kStageCount] = {-1, -1, -1, -1, -1, -1, -1, -1, -1};  // -1: not measured
    };
    Stats CurrentStats() const { return m_stats; }
    // A22 (TASK-LATENCY-EMA): the smoothed latency the panels show - an EMA over at most one
    // latency sample per display frame, alpha 0.02 (VD's overlay lerp, PerformanceOverlay.cs
    // :386). <0: no sample yet. The raw 1 s window average stays in Stats::latencyMs for the
    // diagnostics (rc vr rx 1s, StatusJson, ReportDecode).
    double LatencyDisplayMs() const { return m_latencyEma; }
    // A USB cable to the PC: the setting, and what the headset says about it.
    const Platform::UsbNetwork& UsbNetwork() const { return m_usbNetwork; }
    void SetUsbCable(bool on);
    float WarpProgress() const { return m_warp; }
    float ModeTime() const { return m_modeTime; }
    // A picture of a sky, or an empty texture for those without one.
    const Texture& EnvironmentThumbnail(const std::string& key);

   private:
    void Init();
    void Shutdown();
    void HandleAndroidEvents();
    void Frame();
    nlohmann::json StreamSettingsForPc();
    nlohmann::json SettingsUpdateForPc();
    void FollowDisplayRate();
    void UpdateInput(const FrameState& frame, float dt);
    void UpdateStickCalibration();
    void UpdateTracking(const FrameState& frame);
    void UpdateBody(const FrameState& frame);
    void CreateVrSwapchain();
    void ReadMotion(const std::vector<uint8_t>& metadata);
    void GenerateFrame(const FrameState& frame);
    void ProcessNetwork();
    void HandleControl(const json& m);
    void PumpHmdLog();
    void StopHmdLogPump();
    void OnVideoFrame(rc::ReceivedFrame&& frame);
    void ConfigureDesktopStreams(const json& streams);
    void ConfigureVrStream(const json& stream);
    void LayoutMonitors(bool force);
    void LayoutHome(bool force);
    void UpdateMode(float dt);
    void EnterMode(Mode m);
    void LatchVideo(const FrameState& frame, bool late);
    void RenderEyes(const FrameState& frame, float dt);
    void BuildLayers(const FrameState& frame, bool hasEyeProjection);
    void SendHello();
    void CreateWindows();
    void ReleaseAllInputState(bool sendNetworkUp);
    void DisconnectNow();
    void PollDebugProperties();
    bool VrFrameAvailable() const { return m_vrHasFrame; }

    android_app* m_android;
    Assets m_assets;
    HeadsetSettings m_settings;
    HeadsetSettings m_lastSavedSettings;
    std::string m_settingsPath;

    XrBackendType m_xr;
    XrInput m_input;
    std::unique_ptr<Headset> m_headset;
    std::thread m_screenshotThread;  // polls the screenshots folders; joined at shutdown
    bool m_facePermissionAsked = false;
    bool m_gazePermissionAsked = false;
    void UpdateFace(const FrameState& frame);
    bool m_bodyPermissionAsked = false;
    SkyRenderer m_sky;
    UiRenderer m_ui;
    SceneRenderer m_scene;
    HandRenderer m_hands;
    TrackedArm m_passthroughArms[2];
    std::vector<XrVector3f> m_passthroughVertices;
    std::vector<uint32_t> m_passthroughIndices;
    WindowManager m_windows;
    Discovery m_discovery;
    Cloud m_cloud;
    StreamClient m_client;
    AudioPlayer m_audio;
    MusicPlayer m_music;
    kb::Keyboard m_keyboard;
    MicCapture m_mic;
    bool m_micReleased = false;  // stopped in the background; taken again in front
    void ReleaseMicInBackground();
    void UpdateBackgroundSleep();
    int64_t m_bgSinceNs = 0;
    bool m_bgVrPaused = false;

    bool m_initialized = false;
    std::atomic<bool> m_exit = false;
    // One screenshot at a time: the PC confirms each with screenshot.saved before the next.
    std::atomic<bool> m_shotSending = false;
    int64_t m_shotSendingSince = 0;
    bool m_disconnectRequested = false;
    Mode m_mode = Mode::Home;
    float m_modeTime = 0;
    float m_time = 0;
    int64_t m_lastFrameNs = 0;
    Pose m_head;
    int m_spaceGeneration = 0;

    // Network -> main thread
    std::mutex m_netMutex;
    std::vector<json> m_controlQueue;
    uint64_t m_cloudConnectionGeneration = 0;
    // HMD log sync (rc::msg::kHmdLog): pushes the previous run's log once, then the
    // live log's growth, so evidence lands next to streamer.log without adb.
    bool m_hmdLogPrevDone = false;          // nothing more to send for the previous run
    std::FILE* m_hmdLogFile = nullptr;      // read cursor into this run's log
    size_t m_hmdLogOffset = 0;              // bytes of the live log already sent
    uint32_t m_hmdLogGen = 0;               // FileLogGeneration() currently opened
    int64_t m_hmdLogNextPumpNs = 0;         // 0 = no PC connected yet
    // PC log takeover ("log.control"): the PC's record switch and three-position
    // level also govern this headset. Defaults = the legacy full behavior, so a
    // PC that never sends log.control (old build) changes nothing.
    //
    // Log audit P2-3: only the record half lives here. The level used to be mirrored into an
    // App::m_logLevel that nothing ever read - rv::FileLogSetPolicy() hands it straight to
    // file_log.cpp's own g_logLevel, which is the one the sink filters on - so the member was
    // write-only state that could only drift from the value actually in force. m_logRecord is
    // kept because App::PumpHmdLog reads it.
    std::atomic<bool> m_logRecord{true};    // false: don't write the file, don't pump it
    json m_loggedSettings = json::object(); // last logged settings snapshot for change-diff logging

    json m_serverInfo = json::object();
    json m_serverStats = json::object();
    std::map<std::string, uint64_t> m_appliedPcRevisions;
    std::map<std::string, uint64_t> m_localEditPcRevisions;
    std::string m_settingsSyncPcId;
    uint64_t m_settingsUpdateRevision = 0;
    json m_lastSyncedSettings = json::object();
    std::vector<MonitorInfo> m_monitors;
    std::vector<GameInfo> m_games;
    std::map<std::string, Texture> m_envThumbnails;
    std::deque<Notice> m_notices;
    std::string m_vrState = "idle";
    std::string m_vrProducer, m_vrApp;
    // Set when the user leaves VR while its app keeps running on the PC: the vrState
    // updates that keep arriving must not yank them back in. Cleared when VR has been
    // inactive on the PC for a while, so the next app it starts still pulls the headset in.
    bool m_vrLeftByUser = false;  // the user left VR: stay on the desktop until they return
    // When the PC last reported VR as launching or running (m_time), to tell a VR app that
    // just started from the same one coming back after a stream restart.
    float m_vrLastActive = -1e9f;
    // The display's rate when it stays off the one asked for (0: it's on it), for the PC to
    // render at, and since when it has been off (m_time).
    float m_displayHzForPc = 0;
    float m_displayOffSince = -1;
    float m_displayCheckAt = 0;

    // Video
    std::string m_problem;
    bool m_haveLast = false, m_lastIsCloud = false;
    DiscoveredPc m_lastLan;
    CloudPc m_lastCloud;
    float m_retryUntil = 0, m_lastRetry = 0;
    int m_retryAttempt = 0;
    bool m_reconnectAutoConnecting = false;
    float m_gamesRequestedAt = -100;
    bool m_gamesAnswered = false;
    float m_noPcsSince = -1;
    float m_storageNoticeAt = 0;      // app time to check storage once at (0/-1: done or n/a)
    bool m_requestedStorage = false;  // asked for the storage permission this session
    float m_abHeld = 0;
    float m_gripsHeld = 0;  // both grips, for the keyboard
    float m_sticksHeld = 0; // L3 + R3, for stats overlay
    bool m_sticksChord = false;
    float m_r3Held = 0;     // R3 long-press in desktop mode, for recenter
    bool m_r3Recentered = false;
    int m_lastMouseHand = 1;
    std::string m_spokenProblem;
    Vec3 m_smoothDir[2];
    StickDeadzoneCalibration m_stickCalibration[2];
    void ReconnectTick();
    void RecoverFailedDecoders();
    std::mutex m_decoderMutex;
    std::map<uint8_t, std::shared_ptr<VideoDecoder>> m_decoders;
    std::map<uint8_t, int64_t> m_decoderRetryNs;
    std::map<uint8_t, int> m_decoderFailStreak;
    std::map<int, int> m_failedTierFloor;  // codec enum -> next start tier (0..2) after tier-0 fails with 0 decoded frames
    std::map<uint8_t, bool> m_streamTenBit;  // streamId -> live kVideoHdr10 bit
    std::string m_runtimeCodecFallback;
    int m_runtimeTenBitFallback = -1;  // -1 = unset, 0 = 8-bit, 1 = 10-bit
    std::map<uint8_t, DesktopStreamInfo> m_desktopStreams;
    std::map<uint8_t, XrSwapchainGl> m_monitorLayers;
    std::map<uint8_t, bool> m_monitorFresh;
    bool m_monitorsVisible = true;
    bool m_monitorsLaidOut = false;
    int m_vrEyeWidth = 0, m_vrEyeHeight = 0;
    int m_vrCodedEyeWidth = 0, m_vrCodedEyeHeight = 0;
    rc::VideoCodec m_vrCodec = rc::VideoCodec::HEVC;
    // Foveated encoding: the stream's frames are squeezed (see rc::VrFoveationMetadata);
    // m_vrEyeWidth x m_vrEyeHeight is the size they're stretched back to.
    bool m_vrFoveated = false;
    VideoFoveation m_vrFoveation;
    void UpdateVrFoveationFromMeta(const float foveaStart[2][2]);
    // Where the eyes look: the family's own eye tracking, or XR_EXT_eye_gaze_interaction.
    bool ReadGaze(XrTime time, rc::GazePayload& out);
    XrSwapchainGl m_vrSwapchain;
    // Per-eye VR projection swapchains when a single side-by-side swapchain would exceed
    // the runtime's swapchain width limit (e.g. >4096 on mobile OpenXR compositors).
    XrSwapchainGl m_vrEyeSwapchains[2];
    bool m_vrSplitEyes = false;
    // ROUND32 H2: a swapchain whose image wait gave up is not "ready" either - the frame loop already
    // drops frames for it (AcquireImage returns 0), and calling this false is what routes it through
    // CreateVrSwapchain(), which destroys and rebuilds it. That is the whole recovery for a
    // compositor that stopped signalling the fence: dropped frames for a frame or two, not a freeze.
    bool VrSwapchainReady() const {
        if (m_vrSplitEyes) {
            return m_vrEyeSwapchains[0].handle != XR_NULL_HANDLE && m_vrEyeSwapchains[1].handle != XR_NULL_HANDLE &&
                   !m_vrEyeSwapchains[0].needsRecreate && !m_vrEyeSwapchains[1].needsRecreate;
        }
        return m_vrSwapchain.handle != XR_NULL_HANDLE && !m_vrSwapchain.needsRecreate;
    }
    bool VrSwapchainAcquired() const {
        return m_vrSplitEyes ? (m_vrEyeSwapchains[0].imageAcquired || m_vrEyeSwapchains[1].imageAcquired)
                             : m_vrSwapchain.imageAcquired;
    }
    // The performance overlay in a game: a compositor layer of its own (see Frame).
    void UpdateStatsLayer(Window* stats, bool active, float dt);
    XrSwapchainGl m_statsLayer;
    bool m_statsLayerActive = false;
    // Menus and other UI windows as compositor layers, like the monitors: drawn into the eye
    // images they went through two resamplings and looked blurry next to them.
    void UpdateUiLayers();
    std::map<std::string, XrSwapchainGl> m_uiLayers;
    std::vector<Window*> m_orderedUiWindows;
    int64_t m_statsDrawnNs = 0;
    bool m_vrUpscaleSetting = false;  // the setting m_vrSwapchain was made for
    bool m_vrUpscaled = false;        // m_vrSwapchain is sized for the upscaler
    bool m_vrHasFrame = false;
    float m_vrNoPicture = 0;  // seconds the PC has said "running" without a picture we could show
    rc::VrFrameMetadata m_vrMeta{};
    rc::LinkPolicyState m_linkPolicy{};  // VD-OFFLINE: pace policy observation (log only, not wired)
    int m_linkPolicyTicks = 0;  // VD-OBSERVE: 1 Hz ticks, log every 5th
    std::vector<int8_t> m_motionGrid;
    int m_motionWidth = 0, m_motionHeight = 0, m_motionBlock = 0;
    int64_t m_motionFrameNs = 0;   // time between the two frames it compares
    double m_motionIntervalSmoothNs = 0;  // that interval, smoothed, for how far a generated frame may reach
    float m_lastGenCap = 0;
    bool m_motionMoves = false;    // something moves: generating a frame would change the picture
    bool m_motionConsistent = true;  // ...and as one motion, not rotation or deformation
    int m_motionGateMoving = 0, m_motionGateMean = 0, m_motionGateSpread = 0, m_motionGateFar = 0;
    int m_motionGateCoherent = 0, m_motionGateGlobal = 0;
    uint32_t m_motionPackets = 0, m_motionPacketFailures = 0;
    uint32_t m_motionFailureCounts[4]{};  // 1: short metadata, 2: invalid header/timing, 3: bad runs
    uint32_t m_motionHeaderFailures[5]{};  // width, height, block, timestamp, unknown
    size_t m_motionMetadataBytes = 0;
    rc::MotionHeader m_lastMotionHeader{};
    rc::MotionHeader m_lastMotionFailureHeader{};
    uint64_t m_lastMotionFailureTrackingNs = 0;
    int m_motionFailure = 0;
    bool m_vrLatched = false;      // this display got a new VR frame
    // A freshly decoded frame earns exactly one generated frame, spent by the first empty
    // display slot; the next empty slot repeats instead.
    rc::FrameGenerationQuota m_genQuota{};
    bool m_genQuotaAnnounced = false;
    uint32_t m_generatedFrames = 0;
    uint32_t m_generatedFramesWindow = 0;
    rc::FrameGenerationStats m_generationWindow;
    struct GenerationDiagnostics {
        uint32_t calls = 0, attempts = 0, quotaBlocked = 0, generated = 0;
        uint32_t acquireFailed = 0, drawFailed = 0, releaseFailed = 0;
        uint32_t noMotionMissingPacket = 0, noMotionStillField = 0, forcedGenerated = 0;
        rc::GenerationDecision last{};
        void ResetWindow() {
            calls = attempts = quotaBlocked = generated = 0;
            acquireFailed = drawFailed = releaseFailed = 0;
            noMotionMissingPacket = noMotionStillField = forcedGenerated = 0;
        }
    } m_generationDiag;
    struct LatchDiagnostics {
        uint32_t noImage = 0, metadataMissing = 0, swapchainMissing = 0;
        uint32_t acquireFailed = 0, releaseFailed = 0;
        void ResetWindow() {
            noImage = metadataMissing = swapchainMissing = 0;
            acquireFailed = releaseFailed = 0;
        }
    } m_latchDiag;
    struct GpuSyncDiagnostics {
        uint32_t releases = 0, alreadyComplete = 0, blocked = 0, timedOut = 0, fenceFailed = 0;
        uint64_t waitNsTotal = 0, waitNsMax = 0;
        uint32_t skewSamples = 0;
        uint64_t skewNsTotal = 0, skewNsMax = 0;
        void ResetWindow() { *this = GpuSyncDiagnostics{}; }
    } m_gpuSyncDiag;
    int m_vrGpuSyncMode = 0;  // 0=wait_each (default), 1=poll_only, 2=single_tail_wait
    std::string m_lastInvalidVrGpuSyncMode;
    size_t m_vrMetadataBytes = 0;
    uint32_t m_generatedSkipped = 0;
    int64_t m_generatedLogNs = 0;
    // Zero-generation causal trace: at most 6 fixed-size samples per logging window,
    // written in place (no per-frame allocation).  Printed as one extra line only in a
    // window with attempts>0 but generated==0, to explain "30-50 frames, 0-2 generated".
    struct ZeroGenSample {
        // Wire sequence (VideoSender::m_frameIndex), NOT the PC's producer counter.  A stale
        // or oversize drop on the PC advances only the producer, so the two spaces drift by
        // the number of dropped frames; trackingTimestampNs is the shared key.
        uint32_t frameIndex = 0;
        uint32_t localSeq = 0;    // local rejection ordinal, orders samples inside a window
        uint64_t trackingTimestampNs = 0;  // VrFrameMetadata field, byte-identical on both ends
        uint8_t reason = 0;   // rc::GenerationRejectReason
        uint8_t flags = 0;    // bit0 moves, bit1 consistent, bit2 hasMeta, bit3 quotaLeft>0
        uint16_t motionBytes = 0;  // 0 = no motion field (off / mailbox miss / oversize)
        float sinceMs = 0, smoothMs = 0, amount = 0, cap = 0;
    };
    ZeroGenSample m_zeroSamples[6]{};
    uint8_t m_zeroSampleCount = 0;
    uint32_t m_zeroGenFrameIndex = 0;
    // Frame index of the most recent VR picture Latch() handed over. GenerateFrame() runs on
    // display slots that latched nothing, so this is the last frame the PC could have keyed
    // a warning by; it stays put until the next latch, it is not a local counter.
    uint32_t m_vrFrameIndex = 0;
    uint32_t m_vrFrames = 0;
    uint32_t m_seqWindowMin = 0;  // ROUND20 T4: decoded-frame seq range for the diag line
    uint32_t m_seqWindowMax = 0;

    // Tracking / latency
    double m_pipelineLatencyMs = 45;
    // The USB cable to the PC, as Android reports it, checked once a second.
    void UpdateUsbNetwork();
    Platform::UsbNetwork m_usbNetwork;
    int64_t m_usbCheckedNs = 0;
    // Steering the PC's frame timing so frames are decoded just before the late latch.
    void SteerVrTiming(const FrameState& frame);
    int64_t m_lateLatchNs = 0;
    // Where a VR frame's time on the headset goes, for the log: from waking for a display to
    // picking the game's picture up, from there to handing it to the compositor, and the GPU's
    // time drawing it.
    void TimeVrDraw(bool begin);
    void LogVrTiming(const FrameState& frame, int64_t wokeNs);
    // Hands a VR swapchain image back only after the draws into it have actually completed, so
    // the compositor can never sample a half-drawn eye.  Fences are polled with a zero timeout
    // first: when the runtime's implicit sync already covered it nothing blocks, and the log
    // says so.  count==2 (split eyes) also yields the right-eye tail after the left finished.
    void SyncGpuBeforeRelease(const GLsync* fences, int count);
    int64_t m_vrLatchNs = 0;
    int64_t m_vrLatchedDisplayNs = 0;
    double m_timingWakeLeadNs = 0, m_timingLatchNs = 0, m_timingSubmitNs = 0, m_timingGpuNs = 0;
    int m_timingFrames = 0, m_timingGpuFrames = 0;
    int64_t m_submitNs = 0;           // ROUND18 L8-TELEM: when xrEndFrame returned for the frame being logged
    double m_submitLitSumMs = 0;      // ROUND18 L8-TELEM: submit->lit per 1 s window, summed for the diag line
    uint32_t m_submitLitFrames = 0;
    int m_displayDeltaFile = 0;       // ROUND19 E1 probe: files/display_delta.txt, clamped to [-3, 0] frames
    int m_displayDeltaApplied = 0;    // ROUND19 E1 probe: the delta the last EndFrame committed with (0 off-VR)
    // ROUND20 L17: the diagnostics switch panel (files/ switches, polled once a second).
    int m_forceEncodeScale = 0;       // force_encode_scale.txt: 0 off, else 50-100
    int m_forceFoveation = 2;         // force_foveation.txt: 0 off, 1 on, 2 follow settings
    int m_forceFoveaDebug = 2;        // force_fovea_debug.txt: 0 off, 1 on, 2 follow settings
    int m_forceRefresh = 0;           // force_refresh.txt: 0 off, else 72/90
    bool m_decodeQuantiles = false;   // decode_stats.txt: decode p50/p95 in the diag line
    std::string m_gpuTier = "mid";
    // TASK-DEC-PERCENTILE-2026-11-20 §1.3: per-frame decode costs from the VR decoder's
    // output thread; Percentile() feeds the diag line's dec p50/p95 (no more -1.0/-1.0
    // placeholder) and the debug-gated 1 Hz line. Reset rides the 5 s flow window.
    rc::DecodeMsSamples m_decSamples;
    rc::DecodeMsSamples m_decSamples1s;  // always-on 1 s window reported in stats.client
    uint32_t m_queueDropsPrev = 0;
    // Where the stream's frames went in the same 5 s: displays, the ones with a new picture,
    // pictures decoded after the late latch, and the decoder's count when the window began.
    // Each controller's last tracked pose, kept for SteamVR while it sleeps (UpdateTracking).
    rc::Pose m_controllerPose[2] = {};
    bool m_haveControllerPose[2] = {false, false};
    // Each bare hand's last tracked root pose, for the frames hand tracking blinks out while
    // the hand is still the input (UpdateTracking).
    rc::Pose m_handPose[2] = {};
    bool m_haveHandPose[2] = {false, false};
    int m_flowDisplays = 0, m_flowShown = 0, m_flowLate = 0;
    int m_diagFlowDisplays = 0, m_diagFlowShown = 0, m_diagFlowLate = 0;
    uint32_t m_flowGenerated = 0;  // TASK-POLICY-FIX-TESTS-2026-11-20 §B: this window's display slots drawn from an extrapolated frame
    uint32_t m_genFramesPrevSlot = 0;  // m_generatedFrames as of the previous display slot (per-slot delta, see LogVrTiming)
    uint32_t m_flowDecodedStart = 0;
    double m_flowDecodeMaxMs = 0;
    uint32_t m_statsDropStale = 0, m_statsSkippedPrev = 0;  // ROUND18 L5: stale frames dropped per 1 s
    // A23 (TASK-QUEUE-BOUND-2026-11-22): frames dropped at the decode submission point
    // (OnVideoFrame) because they queued longer than rc::kQueueDropMs since arrival, the
    // consecutive-drop counter the keyframe request cadence rides (reset whenever a
    // frame passes the gate), and the last time the overflow was logged (throttled to 5 s).
    // Written only under m_decoderMutex.
    uint32_t m_queueDrops = 0;
    uint32_t m_queueDropStreak = 0;
    // A46: persistent, PER-STREAM reference-chain state. Any queue drop sets it true;
    // only a keyframe actually reaching Submit clears it. It replaces the old rule
    // that treated a passing (P) frame as "recovered" - that rule let a 1-4 frame
    // drop ask for no keyframe at all and left the chain broken forever (cap100,
    // 11-13% of sessions). While true, every passing frame actively re-requests.
    std::map<uint8_t, bool> m_refChainBroken;
    int64_t m_queueDropLogNs = 0;
    int64_t m_timingLogNs = 0;
    GLuint m_vrTimer = 0;
    bool m_vrTimerChecked = false, m_vrTimerRunning = false, m_vrTimerPending = false;
    double m_latchLeadNs = 0;          // late latch -> display, averaged
    double m_phaseMarginNs = 3e6;      // how early a frame should be ready, from how much arrivals vary
    std::vector<double> m_phaseErrors;
    int64_t m_phaseSentNs = 0;
    // What covers the time arrivals vary by: the margin alone, with no picture waiting (0),
    // or, when no margin shorter than a frame would do, a picture waiting as well (1), which
    // is how it was before the PC could let waiting pictures run out (CatchUpVr).
    int m_queueWanted = 1;
    std::deque<std::pair<int64_t, float>> m_arrivalSpread;  // when measured; ns later than the average arrival
    void CatchUpVr(VideoDecoder& decoder, int waiting, const FrameState& frame);
    // The PC moves its frame timing later when asked ("slipNs"), and what it moves, SteamVR's
    // vsync, is what paces the game. An OpenXR game keeps its own time. Off unless turned on
    // (debug.rincast.slip): measured on a Quest 3, a picture waiting gave lower latency.
    bool PcSlips() const {
        return m_debugSlip && m_serverInfo.value("vrPhaseSlip", false) && m_vrProducer == "steamvr";
    }
    int64_t m_behindSinceNs = 0;    // pictures have been waiting since: the 150 ms being looked at
    int m_behindLeast = 0;          // the fewest waiting in that time
    int m_behindLatches = 0, m_behindOver = 0;  // displays in that time, and those with more waiting than wanted
    int64_t m_slipUntilNs = 0;      // the PC is moving its frames later until then
    int m_slipFrom = 0;             // how many waited when it was asked to
    int m_slipLeast = 0;            // the fewest waiting since
    int64_t m_slipRetryNs = 0;      // asking didn't help: not again before
    std::deque<int64_t> m_slips;    // when it was asked with no picture meant to wait, lately
    int64_t m_queueKeptUntilNs = 0;  // pictures waited again right after running out: one stays until then
    int64_t m_queuePolicyLogNs = 0;
    // For the log: how long before the late latch each frame was decoded, how many newer
    // pictures waited when each was taken (0, 1, 2 or more), and how often the PC was asked.
    std::vector<float> m_flowSlackMs;
    int m_flowWaiting[3] = {0, 0, 0};
    int m_flowSlips = 0;
    std::map<uint64_t, int64_t> m_trackingSent;  // target time -> sample time
    std::mutex m_trackingSentMutex;              // written by whichever thread sends (SendPose)
    // Tracking can go out from a thread of its own, held back so it reaches the PC just before
    // SteamVR takes a pose (rc::msg::kVrPoseWait), and with the head and controllers located
    // again then: games render with a pose sampled that much later. UpdateTracking hands it
    // each frame's packet.
    struct HeldPose {
        rc::TrackingPayload t{};
        rc::GazePayload gaze{};
        bool hasGaze = false;
        rc::ControllerAimPayload aim{};  // validMask 0: none
        XrTime target = 0;
        bool relocateHead = false;
        bool relocateGrip[2] = {false, false};
        int64_t sendAtNs = 0;
    };
    void PoseThread();
    void SendPose(HeldPose& p);  // either thread
    void OnPoseWait(const json& m);
    std::thread m_poseThread;
    std::mutex m_poseMutex;
    std::condition_variable m_poseCv;
    std::optional<HeldPose> m_heldPose;
    bool m_poseThreadStop = false;
    double m_poseHoldNs = 0;       // how long poses are held back (main thread)
    int64_t m_poseWaitNs = -1, m_poseWaitLowNs = 0, m_poseWaitAtNs = 0;  // the PC's last report

    // Input state
    struct HandState : DesktopMouseButtonState {
        bool menu = false;
        float menuHeld = 0;
        bool menuLongFired = false;
        int lastMenuPress = 0;
        bool primary = false;
    } m_handState[2];
    // UX P2-13: the left menu key's quick bar is a LONG press in both modes now, timed by
    // HandState::menuHeld / menuLongFired above. The double-press detector that Desktop used to
    // run instead - a 400 ms window, m_lastMenuPressNs and m_menuDoublePending - is gone, so
    // nothing here carries state from a press edge to a release edge any more.
    // Tracked hands have no X key, so holding the left pinch on empty space summons the
    // keyboard instead: how long it has been held, and whether this hold already fired.
    float m_handPinchHeld = 0;
    bool m_handPinchFired = false;
    struct DockDragLink {
        bool active = false;
        std::string anchorId;
        struct Snap {
            std::string id;
            Pose pose;
        };
        std::vector<Snap> rest;
        struct Rel {
            std::string id;
            Vec3 localPos;
            Quat localRot;
        };
        std::vector<Rel> followers;
    } m_dockDragLink;
    WindowHit m_hits[2];
    WindowManager::HandRay m_rays[2];
    uint32_t m_pointerSeq = 0;
    std::mutex m_batteryMutex;  // render thread samples; tracking thread sends
    rc::BatteryPayload m_battery{};
    int64_t m_batteryAt = 0;

    // Transitions
    VrIdleExitTracker m_vrIdleTracker;
    bool m_wasXrRunning = false;
    float m_warp = 0;           // hyperspace visibility
    float m_warpPhase = 0;
    float m_warpSpeed = 0;
    float m_arrival = 0;        // 0..1 crossfade into the VR stream
    bool m_vrOverlay = false;
    Quat m_tunnelOrientation;

    Stats m_stats;
    double m_vrTargetMbps = 0.0;
    bool m_vrSharpenBitrateOk = true;
    bool m_fovCmpValid = false;
    int64_t m_fovCmpLastLogNs = 0;
    double m_fovCmpPrevRt[2][4] = {};
    float m_fovCmpPrevMeta[2][4] = {};
    float m_lastDebugPoll = 0;
    std::string m_debugUi, m_debugTab, m_debugPc;
    float m_debugPreLatchMs = 0;    // debug.rincast.prelatch_ms
    bool m_debugSlip = false;       // debug.rincast.slip
    bool m_debugNoWait = false;     // debug.rincast.nowait
    bool m_debugPoseHold = true;    // debug.rincast.pose_hold
    std::set<std::string> m_placed;  // windows that have been positioned at least once
    int64_t m_statsWindowStart = 0;
    rc::FrameGenerationStats m_genStats;
    double m_latencySum = 0;
    uint32_t m_latencyCount = 0;
    // A22 (TASK-LATENCY-EMA): the panels' latency display, an EMA over at most one latency
    // sample per display frame, alpha 0.02 (VD's overlay lerp, PerformanceOverlay.cs:386).
    // <0: no sample yet. The window average above keeps its raw sums for the diagnostics.
    double m_latencyEma = -1.0;
    // One display frame's staged latency sample: the VR latch's pose age when the pose hit,
    // else a desktop latch's transport age; the EMA consumes it once, at the end of the late
    // latch, so pose age and transport age can't take turns inside the same EMA update.
    double m_frameLatencyMs = -1.0;
    double m_stageSum[kStageCount] = {};
    uint32_t m_stageFrames[kStageCount] = {};
    void AddStages(const double (&ms)[kStageCount]);

    // Layers built each frame (deque keeps element addresses stable across push_back until EndFrame)
    std::deque<XrCompositionLayerQuad> m_quadLayers;
    std::deque<XrCompositionLayerCylinderKHR> m_cylinderLayers;
    std::deque<XrCompositionLayerSettingsFB> m_layerSettings;
    XrCompositionLayerProjection m_vrLayer{};
    XrCompositionLayerProjectionView m_vrViews[2]{};
    std::vector<const XrCompositionLayerBaseHeader*> m_underlays;
    std::vector<const XrCompositionLayerBaseHeader*> m_overlays;
    // Update check: worker thread fetches the latest GitHub release without blocking the UI.
    std::atomic<int> m_updateState{0};
    mutable std::mutex m_updateMutex;
    std::string m_updateTag, m_updateUrl;
    std::thread m_updateThread;
};

}  // namespace rv
