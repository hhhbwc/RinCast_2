#include "app.h"

#ifdef __ANDROID__
#include <android/log.h>
#include <dirent.h>
#include <sys/stat.h>
#include <chrono>
#include <fstream>
#include <android_native_app_glue.h>
#include <sys/resource.h>
#include <sys/system_properties.h>
#include <unistd.h>
#else
#include <unistd.h>

#include <atomic>
#include <csignal>
#include <cstdlib>
#endif

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <limits>

#include "../platform/jni_bridge.h"
#include "../xr/thumbstick_deadzone.h"
#include "../gfx/passthrough_geometry.h"

#include <net/if.h>
#include "rc/crypto.h"
#include "rc/fovea_placement.h"
#include "rc/frame_queue_bound.h"  // A23 (TASK-QUEUE-BOUND-2026-11-22): the decode queue bound
#include "rc/hand_skeleton.h"
#include "rc/log_text.h"
#include "rc/platform.h"
#include "rc/protocol.h"
#include "rc/settings_bounds.h"
#include "rc/vr_queue_policy.h"
#include "stb/stb_image.h"
#include "background_sleep_logic.h"
#include "file_log.h"
#include "keyboard_summon_logic.h"
#include "log_policy.h"
#include "monitor_layout_logic.h"
#include "strings.h"

namespace rv {

namespace screens {
void Build(App& app, WindowManager& wm);
void SetPage(int page);
void ToggleMenu(App& app);
void OnOverlayClosed(App& app);
}

#ifndef RINCAST_BUILD_ID
#define RINCAST_BUILD_ID "dev"
#endif
static const char* kVersion = RINCAST_VERSION_STRING;

App::~App() {
    m_cloud.Stop();  // cancels any in-flight Platform::Http, including the update check
    if (m_updateThread.joinable()) m_updateThread.join();
    Shutdown();
}

#ifdef __ANDROID__
App::App(android_app* androidApp) : m_android(androidApp), m_assets(androidApp->activity->assetManager) {}

static void OnAppCmd(android_app* app, int32_t cmd) {
    auto* self = static_cast<App*>(app->userData);
    (void)self;
    switch (cmd) {
#ifdef RINCAST_PICO_LEGACY
        case APP_CMD_INIT_WINDOW:
            if (self && app->window) self->OnLegacyWindowInit(app->window);
            break;
        case APP_CMD_TERM_WINDOW:
            if (self) self->OnLegacyWindowTerm();
            break;
#endif
        case APP_CMD_RESUME:
            RC_LOGI("onResume");
            if (self) self->SetDecoderWatchdogSuspended(false);
#ifdef RINCAST_PICO_LEGACY
            if (self) self->OnLegacyForeground(true);
#endif
            break;
        case APP_CMD_PAUSE:
            RC_LOGI("onPause");
            if (self) self->SetDecoderWatchdogSuspended(true);
#ifdef RINCAST_PICO_LEGACY
            if (self) self->OnLegacyForeground(false);
#endif
            break;
        case APP_CMD_DESTROY: RC_LOGI("onDestroy"); break;
        default: break;
    }
}

void App::HandleAndroidEvents() {
    int events;
    android_poll_source* source;
    const int timeout = (!m_xr.Running() && !m_exit) ? 10 : 0;
    while (ALooper_pollOnce(timeout, nullptr, &events, reinterpret_cast<void**>(&source)) >= 0) {
        if (source) source->process(m_android, source);
        if (m_android->destroyRequested) {
            m_exit = true;
            return;
        }
        if (timeout == 0) continue;
        break;
    }
}

void App::Run() {
    // Attached for good: PICO's runtime calls into Java from the app's thread.
    JNIEnv* env = nullptr;
    m_android->activity->vm->AttachCurrentThread(&env, nullptr);
    m_android->userData = this;
    m_android->onAppCmd = OnAppCmd;
    bool finishRequested = false;
    Init();
    while (!m_exit) {
        HandleAndroidEvents();
        if (m_exit) break;
        if (!m_xr.PollEvents()) {
            ANativeActivity_finish(m_android->activity);
            finishRequested = true;
            m_exit = true;
            break;
        }
        if (!m_xr.Running()) {
            if (m_wasXrRunning) {
                m_wasXrRunning = false;
                ReleaseAllInputState(true);
                m_discovery.SetPaused(true);
                m_discovery.SetSearching(false);
                m_vrIdleTracker.Reset();
                m_vrLatched = false;
                m_vrLatchNs = 0;
                m_vrLatchedDisplayNs = 0;
                m_genQuota = {};
            }
            ReleaseMicInBackground();
            UpdateBackgroundSleep();
            m_music.Update(false);  // headset off or asleep: fade out
            continue;
        }
        if (!m_wasXrRunning) m_discovery.SetPaused(false);
        m_wasXrRunning = true;
        Frame();
    }
    Shutdown();
    if (!finishRequested && m_android && m_android->activity && !m_android->destroyRequested)
        ANativeActivity_finish(m_android->activity);
    m_android->activity->vm->DetachCurrentThread();
}

#else
// Linux (the Steam Frame): a plain program that Steam starts. It ends when SteamVR ends the
// session or on SIGINT / SIGTERM.
namespace {
std::atomic<bool> g_quit{false};
void OnSignal(int) { g_quit = true; }

}  // namespace

App::App(android_app* androidApp) : m_android(androidApp) {}

void App::HandleAndroidEvents() {
    if (g_quit) m_exit = true;
}

void App::Run() {
    std::signal(SIGINT, OnSignal);
    std::signal(SIGTERM, OnSignal);
    Init();
    while (!m_exit) {
        HandleAndroidEvents();
        if (m_exit) break;
        if (!m_xr.PollEvents()) {
            m_exit = true;
            break;
        }
        if (!m_xr.Running()) {
            if (m_wasXrRunning) {
                m_wasXrRunning = false;
                ReleaseAllInputState(true);
                m_discovery.SetPaused(true);
                m_discovery.SetSearching(false);
                m_vrIdleTracker.Reset();
                m_vrLatched = false;
                m_vrLatchNs = 0;
                m_vrLatchedDisplayNs = 0;
                m_genQuota = {};
            }
            ReleaseMicInBackground();
            UpdateBackgroundSleep();
            m_music.Update(false);
            usleep(10'000);
            continue;
        }
        if (!m_wasXrRunning) m_discovery.SetPaused(false);
        m_wasXrRunning = true;
        Frame();
    }
    Shutdown();
}
#endif

namespace {
template <class Fn>
struct ScopeGuard {
    Fn fn;
    ~ScopeGuard() { fn(); }
};
template <class Fn>
ScopeGuard(Fn) -> ScopeGuard<Fn>;
}  // namespace

static json HeadsetSettingsForLog(const HeadsetSettings& s);
static json SyncedSettingsSnapshot(const HeadsetSettings& s);

void App::Init() {
    Platform::Init(m_android);
    StartFileLog(Platform::FilesDir());
    RC_LOGI("File log: %s", FileLogPath().c_str());
    m_settingsPath = Platform::FilesDir() + "/settings.json";
    std::error_code firstRunEc;
    const bool firstRun = !std::filesystem::exists(m_settingsPath, firstRunEc);
    m_settings = HeadsetSettings::Load(m_settingsPath);
    m_lastSavedSettings = m_settings;
    RestoreSettingsSyncState();
    m_lastSyncedSettings = SyncedSettingsSnapshot(m_settings);
    m_loggedSettings = HeadsetSettingsForLog(m_settings);
    RC_LOGI("Headset settings loaded: %s", m_loggedSettings.dump().c_str());
    m_xr.SetCompatPlainOpenXr(m_settings.compatPlainOpenXr);
    VideoDecoder::SetCompatPlain(m_settings.compatPlainOpenXr);
    SetLanguage(m_settings.language, Platform::SystemLocale());
    StartScreenshotWatch();
    {
        rc::crypto::IdentitySeed seed{};
        if (!rc::HexDecode(m_settings.deviceSecret, seed.data(), seed.size())) {
            seed = rc::crypto::NewIdentitySeed();
            m_settings.deviceSecret = rc::HexEncode(seed.data(), seed.size());
            m_settings.Save(m_settingsPath);
        }
        m_client.SetIdentity(seed);
    }
    if (!m_xr.Init(m_android, Headset::Extensions()) || !(m_headset = Headset::Create(m_xr)) ||
        !m_xr.StartSession(m_headset->PreferStageSpace() || m_settings.fixedPlaySpace, m_headset->VelocitiesFromPoses())) {
        RC_LOGE("OpenXR initialization failed");
        m_exit = true;
        m_xr.Shutdown();
        return;
    }
    RC_LOGI("Headset family: %s", m_headset->Family());
    const char* rawRenderer = reinterpret_cast<const char*>(glGetString(GL_RENDERER));
    std::string renderer = rawRenderer ? rawRenderer : "";
    std::string rLow = renderer;
    std::transform(rLow.begin(), rLow.end(), rLow.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    std::string platform = SystemProperty("ro.board.platform");
    std::transform(platform.begin(), platform.end(), platform.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    const auto hasR = [&](const char* s) { return rLow.find(s) != std::string::npos; };
    const auto hasP = [&](const char* s) { return platform.find(s) != std::string::npos; };
    const bool lowGpu = hasR("adreno (tm) 5") || hasR("adreno 5") ||
                        hasR("adreno (tm) 61") || hasR("adreno 61") ||
                        hasR("adreno (tm) 62") || hasR("adreno 62") ||
                        hasR("adreno (tm) 63") || hasR("adreno 63") ||
                        hasR("adreno (tm) 64") || hasR("adreno 64") ||
                        hasR("mali-g5") || hasR("mali-g72") || hasR("mali-g76") || hasR("mali-t") ||
                        hasR("powervr") || hasR("swiftshader") ||
                        hasP("msm8998") || hasP("sdm845") || hasP("sda845") ||
                        hasP("rk35") || hasP("mt67");
    const bool highGpu = hasR("adreno (tm) 73") || hasR("adreno (tm) 74") || hasR("adreno (tm) 75") ||
                         hasR("adreno (tm) 76") || hasR("adreno (tm) 8") ||
                         hasR("adreno 73") || hasR("adreno 74") || hasR("adreno 75") || hasR("adreno 8") ||
                         hasR("immortalis-g7") || hasR("immortalis-g9");
    m_gpuTier = lowGpu ? "Low" : highGpu ? "High" : "Mid";
    const char* rawGlVersion = reinterpret_cast<const char*>(glGetString(GL_VERSION));
    RC_LOGI("Device summary: manufacturer='%s' model='%s' device='%s' sdk=%s abi=%s board='%s' gpuTier=%s gl='%s' / '%s'",
            SystemProperty("ro.product.manufacturer").c_str(), SystemProperty("ro.product.model").c_str(),
            SystemProperty("ro.product.device").c_str(), SystemProperty("ro.build.version.sdk").c_str(),
            SystemProperty("ro.product.cpu.abi").c_str(), platform.c_str(), m_gpuTier.c_str(),
            renderer.c_str(), rawGlVersion ? rawGlVersion : "(null)");

    if (firstRun) {
        if (lowGpu) {
            m_settings.SetVrScale(0.6f);
            m_settings.vrSharpen = 0.0f;
            m_settings.upscaling = false;
            m_settings.frameGeneration = false;
#ifdef RINCAST_PICO_LEGACY
            m_settings.refreshRate = pico_legacy::kNeo2RefreshHz;
#else
            m_settings.refreshRate = 72.f;
#endif
            m_settings.vrBitrateMbps = 60;
        } else if (highGpu) {
            m_settings.SetVrScale(0.9f);
            m_settings.vrSharpen = 0.45f;
            m_settings.refreshRate = 90.f;
        } else {
            m_settings.SetVrScale(0.75f);
            m_settings.vrSharpen = 0.35f;
            m_settings.refreshRate = 72.f;
        }
        RC_LOGI("First-run hardware tier: %s (renderer='%s', platform='%s') -> scale=%.2f sharpen=%.2f fps=%.0f bitrate=%d",
                m_gpuTier.c_str(), renderer.c_str(), platform.c_str(), m_settings.vrScale, m_settings.vrSharpen,
                m_settings.refreshRate, m_settings.vrBitrateMbps);
        SaveSettings();
    }
    // The resolution used to count from the runtime's recommended size; it counts from the
    // panel now. The same pixels as before, at the new percentage.
    if (!m_settings.vrScaleOfPanel) {
        uint32_t fullW = 0, fullH = 0;
        m_headset->FullResolution(m_xr, fullW, fullH);
        m_settings.SetVrScale(m_settings.vrScale * float(m_xr.RecommendedWidth()) / float(std::max(1u, fullW)));
        m_settings.vrScaleOfPanel = true;
        SaveSettings();
    }
    std::vector<std::string> startup = m_headset->StartupPermissions();
    // Storage is asked for with the rest, after the first frame (see the frame loop).
    Platform::RequestPermissions(startup);
    // Some systems grant storage quietly (PICO), others need the user (Quest): check
    // once the home screen is up, after the permission dialog had its chance.
    m_storageNoticeAt = m_settings.autoSendScreenshots ? 5.f : 0.f;
    m_input.Init(m_xr, m_headset->Controllers());
    m_sky.Init(m_assets);
    m_music.Load(m_assets);
    m_ui.Init(m_assets);
    m_keyboard.Conf() = m_settings.keyboard;
    kb::Keyboard::Output kbOut;
    kbOut.key = [this](uint16_t vk, bool down) { SendKey(vk, down); };
    kbOut.text = [this](const std::string& t) { SendText(t); };
    kbOut.hide = [this] { ToggleWindow("keyboard", false); };
    kbOut.recenter = [this] {  // back to its spot in front of you, level again
        ClearKeyboardPose();
        if (Window* w = m_windows.Find("keyboard")) {
            w->roll = 0;
            w->pose = PlaceKeyboard();
        }
    };
    kbOut.saved = [this] {
        m_settings.keyboard = m_keyboard.Conf();
        SaveSettings();
    };
    kbOut.imeToggle = [this] { m_client.SendControl({{"type", rc::msg::kImeToggle}}); };
    if (!m_keyboard.Init(m_assets, kbOut)) RC_LOGE("Keyboard: its assets are missing");
    if (!m_scene.Init(m_xr.IsSrgbSwapchain())) {
        RC_LOGE("Scene renderer initialization failed");
        m_exit = true;
        // R7 C-05: m_input/m_scene/m_sky/m_ui already hold OpenXR/GL objects at this point;
        // release them while the XR context and EGL context are still alive instead of
        // letting member destructors run after m_xr.Shutdown() tore the instance down.
        m_input.Shutdown();
        m_keyboard.Shutdown();
        m_scene.Shutdown();
        m_sky.Shutdown();
        m_ui.Shutdown();
        m_headset.reset();
        m_xr.Shutdown();
        return;
    }
    m_hands.Init();
    m_windows.Init(&m_ui, &m_scene);
    m_xr.SetRefreshRate(m_settings.refreshRate);
    m_discovery.Start(Platform::DeviceId(), Platform::DeviceModel());
    m_cloud.Start(m_settings.cloudServer, m_settings.cloudRefreshToken, m_settings.cloudUserName,
                  [this](const std::string& refresh, const std::string& name) {
                      std::lock_guard lock(m_netMutex);
                      m_controlQueue.push_back(json{{"type", "_cloudTokens"}, {"refresh", refresh}, {"name", name}});
                  });

    StreamClient::Callbacks cb;
    cb.onControl = [this](const json& m) {
        std::lock_guard lock(m_netMutex);
        m_controlQueue.push_back(m);
    };
    cb.onVideoFrame = [this](rc::ReceivedFrame&& f) { OnVideoFrame(std::move(f)); };
    cb.onAudio = [this](const uint8_t* d, size_t n) {
        if (n > 0 && d[0] == uint8_t(rc::AudioStream::PcToHeadset)) m_audio.PushPacket(d, n);
    };
    cb.onHaptics = [this](const rc::HapticsPayload& h) {
        std::lock_guard lock(m_netMutex);
        m_controlQueue.push_back(json{{"type", "_haptic"}, {"hand", h.hand}, {"duration", h.durationS},
                                      {"frequency", h.frequency}, {"amplitude", h.amplitude}});
    };
    m_client.SetCallbacks(cb);

    CreateWindows();
    m_poseThreadStop = false;
    m_poseThread = std::thread([this] { PoseThread(); });
    m_lastFrameNs = rc::NowNs();
    m_initialized = true;
    RC_LOGI("RinCast %s (%s) ready", kVersion, RINCAST_BUILD_ID);
}

void App::Shutdown() {
    if (!m_initialized) return;
    m_initialized = false;
    // Stop the screenshot poll before anything it touches goes away.
    if (m_screenshotThread.joinable()) m_screenshotThread.join();
    {
        std::lock_guard lock(m_poseMutex);
        m_poseThreadStop = true;
        m_heldPose.reset();
    }
    m_poseCv.notify_all();
    if (m_poseThread.joinable()) m_poseThread.join();
    m_client.Disconnect();
    StopHmdLogPump();
    m_discovery.Stop();
    m_cloud.Stop();
    m_mic.SetMonitorPlayer(nullptr);
    m_mic.Stop();
    m_audio.Stop();
    m_scene.ClearExternal();
    m_scene.ClearKept();
    m_decoders.clear();
    for (auto& g : m_games) g.image.Destroy();
    m_games.clear();
    for (auto& [k, t] : m_envThumbnails) t.Destroy();
    m_envThumbnails.clear();
    if (m_vrTimer) {
        glDeleteQueries(1, &m_vrTimer);
        m_vrTimer = 0;
    }
    m_vrTimerChecked = m_vrTimerRunning = m_vrTimerPending = false;
    // R7 C-02 / R8 C8-01: release the scene/renderer/font GL objects while the EGL context
    // is still current (m_xr.Shutdown() below destroys it); their Shutdown() methods are
    // null-guarded, so this is safe even if an Init never completed.
    for (auto& w : m_windows.All()) {
        if (w) {
            w->rt.Destroy();
            w->chromeRt.Destroy();
        }
    }
    m_keyboard.Shutdown();
    m_scene.Shutdown();
    m_sky.Shutdown();
    m_ui.Shutdown();
    ResetEmptyVao();
    // ROUND32 H1 (review C-5): the trackers are OpenXR objects of the session and instance this
    // function is about to destroy. PicoFace/PicoBody/QuestFace/QuestEyes stop themselves in their
    // destructors, which run when the App's own members die - after m_xr.Shutdown() below - so the
    // last thing they did was call xrDestroy* through a torn-down loader. Stop and release the
    // headset while the XR context is still alive. Every Stop() is null-guarded, so this is safe
    // whether or not a tracker ever started.
    if (m_headset) {
        m_headset->StopFace();
        m_headset->StopBody();
        m_headset->StopGaze();
        m_headset.reset();
    }
    // R7 C-01: the controller/hand trackers, grip/aim/gaze spaces and the action set are
    // OpenXR objects of the same session/instance. ~XrInput() runs after m_xr.Shutdown()
    // below, so release them explicitly here while the instance is still alive (same
    // ROUND32 H1 standard as the headset trackers above). Shutdown() is null-guarded.
    m_input.Shutdown();
    for (auto& [id, sc] : m_monitorLayers) m_xr.DestroySwapchain(sc);
    m_monitorLayers.clear();
    for (auto& [id, sc] : m_uiLayers) m_xr.DestroySwapchain(sc);
    m_uiLayers.clear();
    m_xr.DestroySwapchain(m_vrSwapchain);
    for (auto& sc : m_vrEyeSwapchains) m_xr.DestroySwapchain(sc);
    m_vrSplitEyes = false;
    m_xr.DestroySwapchain(m_statsLayer);
    m_hands.Destroy();
    m_headset->StopBody();
    m_xr.Shutdown();
    Platform::SetStreamingLocks(false);
}

static json HeadsetSettingsForLog(const HeadsetSettings& s) {
    json j = s.ToJson();
    // "desktopLayouts" is the per-screen arrangement (R7b): an array of a pose, a width, a curve
    // and a tilt per monitor, rewritten whole on every drag end, so diffing it would print a
    // screenful of numbers for one screen moved a centimetre. "desktopHints" is a counter, like
    // the vrMenuHints one already here. Both are headset-local, so neither is a secret - they are
    // left out of the change log for size, not for safety.
    for (const char* omit : {"deviceSecret", "cloudRefreshToken", "cloudUserName", "lastPc",
                             "lastPcAddress", "manualPc", "cloudServer", "vrMenuHints", "keyboard",
                             "desktopLayouts", "desktopHints"})
        j.erase(omit);
    return j;
}

bool App::SaveSettings() {
    m_settings.settingsSyncPcId = m_settingsSyncPcId;
    m_settings.appliedPcRevisions = m_appliedPcRevisions;
    m_settings.localEditPcRevisions = m_localEditPcRevisions;
    if (!m_settings.Save(m_settingsPath)) {
        m_settings = m_lastSavedSettings;
        return false;
    }
    m_lastSavedSettings = m_settings;
    const json cur = HeadsetSettingsForLog(m_settings);
    if (!m_loggedSettings.empty()) {
        for (auto it = cur.begin(); it != cur.end(); ++it) {
            const auto prev = m_loggedSettings.find(it.key());
            if (prev == m_loggedSettings.end() || *prev != it.value()) {
                const std::string oldStr = prev == m_loggedSettings.end() ? "<unset>" : prev->dump();
                const std::string newStr = it.value().dump();
                RC_LOGI("Headset setting changed: %s = %s -> %s", it.key().c_str(), oldStr.c_str(), newStr.c_str());
            }
        }
    }
    m_loggedSettings = cur;
    return true;
}

static json SyncedSettingsSnapshot(const HeadsetSettings& s) {
    return {{"codec", s.codec},            {"tenBit", s.tenBit},             {"adaptiveBitrate", s.adaptiveBitrate},
            {"desktopFps", s.desktopFps},  {"gazeFoveation", s.gazeFoveation}, {"foveaSize", s.foveaSize},
            {"foveaPeriphery", s.foveaPeriphery}, {"streamAudio", s.streamAudio}, {"micPassthrough", s.micPassthrough},
            {"micNoiseSuppression", std::clamp(s.micNoiseSuppression, 0, 2)},
            {"micNoiseStrength", std::clamp(s.micNoiseStrength, rc::bounds::kMicNoiseStrengthMin, rc::bounds::kMicNoiseStrengthMax)},
            {"micVolume", std::clamp(s.micVolume, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax)},
            {"micMonitor", s.micMonitor}};
}

void App::RestoreSettingsSyncState() {
    m_settingsSyncPcId = m_settings.settingsSyncPcId;
    m_appliedPcRevisions = m_settings.appliedPcRevisions;
    m_localEditPcRevisions = m_settings.localEditPcRevisions;
}

bool App::PrepareSettingsSyncForPc(const std::string& serverId,
                                   std::function<bool(HeadsetSettings&)> mutateSettings) {
    if (serverId == m_settingsSyncPcId && !mutateSettings) return true;
    auto previousPcId = m_settingsSyncPcId;
    auto previousApplied = m_appliedPcRevisions;
    auto previousLocal = m_localEditPcRevisions;
    HeadsetSettings previousSettings = m_settings;
    const auto previousRevision = m_settingsUpdateRevision;
    if (serverId != m_settingsSyncPcId) {
        m_settingsSyncPcId = serverId;
        m_appliedPcRevisions.clear();
        m_localEditPcRevisions.clear();
        m_settingsUpdateRevision = 0;
    }
    if (mutateSettings && !mutateSettings(m_settings)) {
        m_settings = std::move(previousSettings);
        m_settingsSyncPcId = std::move(previousPcId);
        m_appliedPcRevisions = std::move(previousApplied);
        m_localEditPcRevisions = std::move(previousLocal);
        m_settingsUpdateRevision = previousRevision;
        return false;
    }
    if (!SaveSettings()) {
        m_settingsSyncPcId = std::move(previousPcId);
        m_appliedPcRevisions = std::move(previousApplied);
        m_localEditPcRevisions = std::move(previousLocal);
        m_settingsUpdateRevision = previousRevision;
        return false;
    }
    return true;
}

bool App::ApplyServerInfo(const json& m) {
    const auto serverId = m.find("serverId");
    if (serverId != m.end() &&
        (!serverId->is_string() || serverId->get<std::string>().empty()))
        return false;
    const auto diagnosis = m.find("diagnosis");
    if (diagnosis != m.end() && !diagnosis->is_string()) return false;
    const std::string diagnosisCode = diagnosis == m.end() ? std::string() : diagnosis->get<std::string>();
    const std::string targetPcId = serverId != m.end() ? serverId->get<std::string>() : m_settingsSyncPcId;
    if (!PrepareSettingsSyncForPc(targetPcId, [&](HeadsetSettings&) { return ApplyPcSettings(m, false); })) {
        RC_LOGW("Server settings rejected: settings validation or persistence failed");
        return false;
    }
    m_lastSyncedSettings = SyncedSettingsSnapshot(m_settings);
    ApplyAudioRuntimeFromSettings();
    m_serverInfo = m;
    // TASK-OPLOGIC-FIX-HMD-2026-11-22 §1.3: the PC's optional diagnosis short code (A21
    // adds it PC-side; absent on old PCs) is what connect-failure text keys off of.
    m_client.SetDiagnosis(diagnosisCode);
    m_hmdLogNextPumpNs = rc::NowNs();  // a PC is listening: start shipping the logs
    return true;
}

void App::MarkLocalSyncedSettings() {
    const json current = SyncedSettingsSnapshot(m_settings);
    for (auto it = current.begin(); it != current.end(); ++it) {
        const auto previous = m_lastSyncedSettings.find(it.key());
        if (previous == m_lastSyncedSettings.end() || *previous != it.value()) {
            m_localEditPcRevisions[it.key()] = m_appliedPcRevisions[it.key()];
        }
    }
    m_lastSyncedSettings = current;
}

// PC 端改了共享设置后推到一体机：本地回填并保存，但**不回传**（避免 PC↔一体机互相回显成环）。
bool App::ApplyPcSettings(const json& info, bool persist) {
    const auto settings = info.find("settings");
    if (settings != info.end() && !settings->is_object()) return false;
    const json emptySettings = json::object();
    const json& s = settings == info.end() ? emptySettings : *settings;
    static constexpr const char* kKeys[] = {"codec", "tenBit", "adaptiveBitrate", "desktopFps", "gazeFoveation",
                                            "foveaSize", "foveaPeriphery", "streamAudio", "micPassthrough",
                                            "micNoiseSuppression", "micNoiseStrength", "micVolume", "micMonitor"};
    const auto recognized = [&](const std::string& key) {
        return std::find(std::begin(kKeys), std::end(kKeys), key) != std::end(kKeys);
    };
    const auto valid = [&](const std::string& key, const json& value) {
        if (key == "codec") {
            if (!value.is_string()) return false;
            const std::string codec = value.get<std::string>();
            return codec == "auto" || codec == "h264" || codec == "hevc" || codec == "av1";
        }
        if (key == "tenBit" || key == "adaptiveBitrate" || key == "gazeFoveation" || key == "streamAudio" ||
            key == "micPassthrough" || key == "micMonitor")
            return value.is_boolean();
        if (key == "micNoiseSuppression")
        {
            if (!value.is_number_integer()) return false;
            const int v = value.get<int>();
            return v >= 0 && v <= 2;
        }
        if (key == "micNoiseStrength") {
            if (!value.is_number()) return false;
            const double v = value.get<double>();
            return std::isfinite(v) && v >= rc::bounds::kMicNoiseStrengthMin && v <= rc::bounds::kMicNoiseStrengthMax;
        }
        if (key == "micVolume") {
            if (!value.is_number()) return false;
            const double v = value.get<double>();
            return std::isfinite(v) && v >= rc::bounds::kMicVolumeMin && v <= rc::bounds::kMicVolumeMax;
        }
        if (key == "desktopFps") {
            if (!value.is_number_integer()) return false;
            // Same window as the PC: 0 = follow the display, otherwise 15..240.
            const int64_t fps = value.get<int64_t>();
            return fps == 0 || (fps >= 15 && fps <= 240);
        }
        if (key == "foveaSize" || key == "foveaPeriphery") {
            if (!value.is_number()) return false;
            const double v = value.get<double>();
            return std::isfinite(v) && v >= 0.0 && v <= 1.0;
        }
        return false;
    };
    for (auto it = s.begin(); it != s.end(); ++it) {
        if (recognized(it.key()) && !valid(it.key(), it.value())) return false;
    }
    json accepted = s;
    const auto revisions = info.find("pcRevisions");
    if (revisions != info.end()) {
        if (!revisions->is_object()) return false;
        for (auto rev = revisions->begin(); rev != revisions->end(); ++rev) {
            bool validRevision = false;
            if (rev->is_number_unsigned()) validRevision = rev->get<uint64_t>() < UINT64_MAX;
            else if (rev->is_number_integer()) {
                const auto value = rev->get<int64_t>();
                validRevision = value >= 0 && uint64_t(value) < UINT64_MAX;
            }
            if (!validRevision) return false;
        }
    }
    if (s.empty()) return true;
    const json emptyRevisions = json::object();
    const json& effectiveRevisions = revisions == info.end() ? emptyRevisions : *revisions;
    {
        for (auto it = accepted.begin(); it != accepted.end();) {
            if (!recognized(it.key())) {
                ++it;
                continue;
            }
            const auto rev = effectiveRevisions.find(it.key());
            bool validRevision = true;
            uint64_t incoming = 0;
            if (rev != effectiveRevisions.end()) {
                if (rev->is_number_unsigned()) {
                    incoming = rev->get<uint64_t>();
                    if (incoming == UINT64_MAX) validRevision = false;
                } else if (rev->is_number_integer()) {
                    const auto value = rev->get<int64_t>();
                    if (value >= 0) incoming = uint64_t(value);
                    else validRevision = false;
                } else {
                    validRevision = false;
                }
            }
            const auto local = m_localEditPcRevisions.find(it.key());
            const auto applied = m_appliedPcRevisions.find(it.key());
            if (!validRevision || (applied != m_appliedPcRevisions.end() && incoming < applied->second) ||
                (local != m_localEditPcRevisions.end() && incoming <= local->second))
                it = accepted.erase(it);
            else
                ++it;
        }
    }
    const auto previousApplied = m_appliedPcRevisions;
    const auto previousLocal = m_localEditPcRevisions;
    const json previousSnapshot = m_lastSyncedSettings;
    if (accepted.contains("codec")) m_settings.codec = accepted["codec"].get<std::string>();
    if (accepted.contains("tenBit")) m_settings.tenBit = accepted["tenBit"].get<bool>();
    if (accepted.contains("adaptiveBitrate")) m_settings.adaptiveBitrate = accepted["adaptiveBitrate"].get<bool>();
    if (accepted.contains("desktopFps")) m_settings.desktopFps = accepted["desktopFps"].get<int>();
    if (accepted.contains("gazeFoveation")) m_settings.gazeFoveation = accepted["gazeFoveation"].get<bool>();
    if (accepted.contains("foveaSize")) {
        const float v = accepted["foveaSize"].get<float>();
        // Auto-floor convention (R7 A-01): <= 0.01 means auto (0), above clamps into
        // [Min, Max]. Identical rule in PC settings.cpp FromJson and ApplyClientInfo;
        // pinned by tools/test-setting-sync.py ("Auto floor").
        m_settings.foveaSize = v > 0.01f ? std::clamp(v, rc::bounds::kFoveaSizeMin, rc::bounds::kFoveaSizeMax) : 0.0f;
    }
    if (accepted.contains("foveaPeriphery")) {
        const float v = accepted["foveaPeriphery"].get<float>();
        // Same auto-floor convention as foveaSize above (R8 C8-03).
        m_settings.foveaPeriphery =
            v > 0.01f ? std::clamp(v, rc::bounds::kFoveaPeripheryMin, rc::bounds::kFoveaPeripheryMax) : 0.0f;
    }
    if (accepted.contains("streamAudio")) m_settings.streamAudio = accepted["streamAudio"].get<bool>();
    if (accepted.contains("micPassthrough")) m_settings.micPassthrough = accepted["micPassthrough"].get<bool>();
    if (accepted.contains("micNoiseStrength")) {
        m_settings.micNoiseStrength = std::clamp(accepted["micNoiseStrength"].get<float>(),
                                                 rc::bounds::kMicNoiseStrengthMin, rc::bounds::kMicNoiseStrengthMax);
        // micNoiseStrength is canonical: the legacy level follows it even when the same payload
        // carries a micNoiseSuppression value, so the pair cannot end up contradictory.
        m_settings.micNoiseSuppression = rc::bounds::NoiseStrengthToLegacyLevel(m_settings.micNoiseStrength);
    } else if (accepted.contains("micNoiseSuppression")) {
        m_settings.micNoiseSuppression = std::clamp(accepted["micNoiseSuppression"].get<int>(), 0, 2);
        if (!m_localEditPcRevisions.count("micNoiseStrength"))
            m_settings.micNoiseStrength = rc::bounds::LegacyNoiseLevelToStrength(m_settings.micNoiseSuppression);
    }
    if (accepted.contains("micVolume")) {
        m_settings.micVolume = std::clamp(accepted["micVolume"].get<float>(),
                                          rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax);
    }
    if (accepted.contains("micMonitor")) m_settings.micMonitor = accepted["micMonitor"].get<bool>();
    if (revisions != info.end() && revisions->is_object()) {
        for (auto it = accepted.begin(); it != accepted.end(); ++it) {
            if (!recognized(it.key())) continue;
            const auto rev = revisions->find(it.key());
            if (rev == revisions->end()) continue;
            uint64_t incoming = 0;
            if (rev->is_number_unsigned()) incoming = rev->get<uint64_t>();
            else if (rev->is_number_integer() && rev->get<int64_t>() >= 0) incoming = uint64_t(rev->get<int64_t>());
            else continue;
            auto& applied = m_appliedPcRevisions[it.key()];
            applied = std::max(applied, incoming);
            const auto local = m_localEditPcRevisions.find(it.key());
            if (local != m_localEditPcRevisions.end() && incoming > local->second) {
                m_localEditPcRevisions.erase(local);
            }
        }
    }
    if (!persist) return true;
    m_lastSyncedSettings = SyncedSettingsSnapshot(m_settings);
    if (!SaveSettings()) {
        m_appliedPcRevisions = std::move(previousApplied);
        m_localEditPcRevisions = std::move(previousLocal);
        m_lastSyncedSettings = std::move(previousSnapshot);
        return false;
    }
    ApplyAudioRuntimeFromSettings();
    return true;
}

void App::ApplyAudioRuntimeFromSettings() {
    const bool connected = m_client.GetState() == StreamClient::State::Connected;
    const bool monitorActive = connected && m_settings.micPassthrough && m_settings.micMonitor && !m_micReleased;
    if (!monitorActive) {
        m_mic.SetMonitorPlayer(nullptr);
        m_audio.SetMonitorEnabled(false);
    }
    if ((m_settings.streamAudio || monitorActive) && connected) {
        if (!m_audio.Running()) m_audio.Start(!m_client.IsRemote() && !m_client.IsVpn());
    } else {
        m_audio.Stop();
    }
    m_audio.SetPcAudioEnabled(m_settings.streamAudio);
    m_audio.SetVolume(m_settings.volume);
    m_audio.SetMonitorEnabled(monitorActive);
    m_mic.SetNoiseStrength(m_settings.micNoiseStrength);
    m_mic.SetGain(m_settings.micVolume);
    m_mic.SetAutoGain(m_settings.micAutoGain);
    m_mic.SetMonitorPlayer(monitorActive ? &m_audio : nullptr);
    if (m_settings.micPassthrough && connected && !m_micReleased && !m_mic.Running())
        m_mic.Start([this](const uint8_t* d, size_t n) { m_client.SendAudio(d, n); });
    else if (!m_settings.micPassthrough || !connected)
        m_mic.Stop();
}

void App::ApplyStreamSettings() {
    const auto previousApplied = m_appliedPcRevisions;
    const auto previousLocal = m_localEditPcRevisions;
    const json previousSnapshot = m_lastSyncedSettings;
    MarkLocalSyncedSettings();
    if (!SaveSettings()) {
        m_settings = m_lastSavedSettings;
        m_appliedPcRevisions = std::move(previousApplied);
        m_localEditPcRevisions = std::move(previousLocal);
        m_lastSyncedSettings = std::move(previousSnapshot);
        return;
    }
    VideoDecoder::SetCompatPlain(m_settings.compatPlainOpenXr);
    m_xr.SetRefreshRate(m_settings.refreshRate);
    // ROUND18 L8-TELEM: the rate the display actually runs at with this config (0: could not read).
    RC_LOGI("Stream config: %.0f Hz asked, %.0f Hz on the display", m_settings.refreshRate, m_xr.RefreshRate());
    ApplyAudioRuntimeFromSettings();
    // Only clear transient codec fallbacks when the user actually changed codec or bit depth.
    if (previousSnapshot.value("codec", std::string()) != m_settings.codec ||
        previousSnapshot.value("tenBit", false) != m_settings.tenBit) {
        std::lock_guard lock(m_decoderMutex);
        m_runtimeTenBitFallback = -1;
        m_failedTierFloor.clear();
    }
    {
        std::lock_guard lock(m_decoderMutex);
        if (previousSnapshot.value("codec", std::string()) != m_settings.codec ||
            previousSnapshot.value("tenBit", false) != m_settings.tenBit) {
            m_runtimeCodecFallback.clear();
            m_decoderFailStreak.clear();
        }
    }
    m_displayHzForPc = 0;
    m_displayOffSince = -1;
    // Send the settings update outside m_decoderMutex: a blocked control socket must not
    // stall the decoder thread waiting on the same lock.
    if (m_client.GetState() == StreamClient::State::Connected)
        m_client.SendControl(SettingsUpdateForPc());
}

json App::SettingsUpdateForPc() {
    if (m_settingsUpdateRevision < UINT64_MAX - 1) ++m_settingsUpdateRevision;
    json message = {{"type", rc::msg::kUpdateSettings},
                    {"settings", StreamSettingsForPc()},
                    {"ackPcRevisions", m_appliedPcRevisions}};
    if (m_settingsUpdateRevision < UINT64_MAX - 1) message["settingsUpdateRevision"] = m_settingsUpdateRevision;
    return message;
}

json App::StreamSettingsForPc() {
    json s = m_settings.StreamSettingsJson();
    if (!m_runtimeCodecFallback.empty()) {
        s["codec"] = m_runtimeCodecFallback;
        if (m_runtimeCodecFallback == "h264") s["tenBit"] = false;
    }
    if (m_runtimeTenBitFallback >= 0) s["tenBit"] = (m_runtimeTenBitFallback != 0);
    if (m_displayHzForPc > 0) s["refreshRate"] = m_displayHzForPc;
    // Without eye tracking, foveated encoding keeps a larger square fixed at the lens centre.
    s["eyesTracked"] = GazeSupported();
    // ROUND20 L17: the diagnostics panel's armed overrides ride the same push.
    if (m_forceFoveation != 2) s["gazeFoveation"] = m_forceFoveation == 1;
    // Always sent, 0 included: the PC keeps the last parsed value when the key is absent,
    // so omitting it at 0 would leave the override armed forever (ROUND20 L17 rework R1).
    s["debugEncodeScalePct"] = m_forceEncodeScale;
    return s;
}

// The PC renders at the rate it's told. When the display stays at another one (the runtime
// keeps its own, or lowers it when hot), frames at the wrong rate stutter: some are never
// shown, or some twice. Tell the PC what the display really runs at, and the setting again
// once the display gets there.
void App::FollowDisplayRate() {
    // When the rate can't be read (hz <= 0), leave the setting; otherwise follow either the
    // extension-reported rate or the measured display period (plain OpenXR / compat mode).
    if (m_time < m_displayCheckAt || !m_xr.Running()) return;
    m_displayCheckAt = m_time + 1.f;
    const float hz = m_xr.RefreshRate();
    if (hz <= 0) return;
    const bool off = std::fabs(hz - m_settings.refreshRate) > 0.5f;
    if (!off) m_displayOffSince = -1;
    else if (m_displayOffSince < 0) m_displayOffSince = m_time;
    // KeepRefreshRate asks again every two seconds: give it a few tries first.
    const float forPc = off && m_time - m_displayOffSince > 6.f ? hz : off ? m_displayHzForPc : 0;
    if (std::fabs(forPc - m_displayHzForPc) < 0.5f) return;
    m_displayHzForPc = forPc;
    RC_LOGI("The PC renders at %.0f Hz: the display is at %.0f, %.0f asked for", forPc > 0 ? forPc : m_settings.refreshRate,
            hz, m_settings.refreshRate);
    if (m_client.GetState() == StreamClient::State::Connected)
        m_client.SendControl(SettingsUpdateForPc());
}

// ---------------------------------------------------------------------------
// Connection management
// ---------------------------------------------------------------------------

void App::SendHello() {
    // (The display description is also sent in client.info once connected.)
}

static json HelloJson(XrBackendType& xr, const Headset& headset, const XrInput& input, const json& settings, const FrameState* frame) {
    json fov = json::array();
    float ipd = 0.063f;
    if (frame) {
        for (int e = 0; e < 2; e++) {
            const auto& f = frame->eyes[e].fov;
            fov.push_back({std::tan(-f.angleLeft), std::tan(f.angleRight), std::tan(f.angleUp), std::tan(-f.angleDown)});
        }
        ipd = Length(frame->eyes[0].pose.position - frame->eyes[1].pose.position);
        if (ipd < 0.05f || ipd > 0.08f) ipd = 0.063f;
    } else {
        fov = {{1.376, 0.839, 0.966, 1.191}, {0.839, 1.376, 0.966, 1.191}};
    }
    // ROUND32 H3: probed for every hello, not once per process. An OS update, a revoked permission
    // or a decoder component that came and went changes what this headset can decode, and the value
    // decides the PC's codec, slice count and foveation; the old `static const` shipped the first
    // answer for the life of the app (HelloJson runs on connect/reconnect only, so this is cheap).
    const DecoderCaps dec = VideoDecoder::CachedCapabilities(0);
    json rates = json::array();
    for (float r : xr.RefreshRates()) rates.push_back(r);
    // The size the PC scales the resolution setting by, and tells SteamVR is its 100%.
    uint32_t eyeW = 0, eyeH = 0;
    headset.FullResolution(xr, eyeW, eyeH);
    json display = {{"eyeWidth", eyeW},
                    {"eyeHeight", eyeH},
                    {"refreshRates", rates},
                    {"ipd", ipd},
                    {"fov", fov}};
    if (eyeW > 0 && eyeH > 0) {
        display["panelWidth"] = eyeW;
        display["panelHeight"] = eyeH;
    }
    return {{"deviceId", Platform::DeviceId()},
            {"deviceName", Platform::DeviceModel()},
            {"model", Platform::DeviceModel()},
            {"controllerProfiles", {input.ControllerProfilePath(0), input.ControllerProfilePath(1)}},
            {"appVersion", kVersion},
            {"display", std::move(display)},
            {"decoders",
             {{"h264", dec.h264}, {"hevc", dec.hevc}, {"hevc10", dec.hevc10}, {"av1", dec.av1}, {"av110", dec.av110},
              {"maxWidth", dec.maxWidth}, {"maxHeight", dec.maxHeight},
              {"maxFpsAtMaxRes", dec.maxFpsAtMaxRes},
              {"androidSdk", dec.androidSdk},
              {"decoderStack", dec.decoderStack ? dec.decoderStack : "unknown"}}},
            {"settings", settings}};
}

static FrameState g_lastFrame;
static bool g_haveFrame = false;
static uint32_t g_noMotionOmittedPacket = 0;

void App::ConnectLan(const DiscoveredPc& pc) {
    m_reconnectAutoConnecting = false;  // ReconnectTick re-marks it only for auto-retry dispatches
    ConnectTarget t;
    t.name = pc.name;
    t.direct = pc.address;
    t.viaVpn = pc.viaVpn;
    if (pc.viaUsb) t.usbNetwork = m_usbNetwork.handle;
    if (!PrepareSettingsSyncForPc(pc.serverId, [&](HeadsetSettings& settings) {
            settings.lastPc = pc.serverId;
            // A link-local address means nothing on another day or cable.
            if (!pc.viaUsb) settings.lastPcAddress = pc.address.IpString();
            return true;
        })) {
        RC_LOGW("LAN connection aborted: settings persistence failed");
        return;
    }
    m_haveLast = true;
    m_lastIsCloud = false;
    m_lastLan = pc;
    {
        std::lock_guard lock(m_netMutex);
        ++m_cloudConnectionGeneration;
    }
    RC_LOGI("Connect requested: path=%s target='%s' addr=%s",
            pc.viaUsb ? "USB" : (pc.viaVpn ? "VPN" : "LAN"), pc.name.c_str(), pc.address.ToString().c_str());
    m_client.Connect(t, HelloJson(m_xr, *m_headset, m_input, StreamSettingsForPc(), g_haveFrame ? &g_lastFrame : nullptr));
    EnterMode(Mode::Connecting);
}

void App::SetUsbCable(bool on) {
    m_settings.usbCable = on;
    Platform::SetUsbNetwork(on);
    const Platform::UsbNetwork u = Platform::GetUsbNetwork();
    if (on && u.state == Platform::UsbNetwork::NotAllowed) {
        RC_LOGW("USB network rejected; not persisting usbCable=true");
        m_settings.usbCable = false;
    }
    SaveSettings();
    m_usbCheckedNs = 0;
}

void App::UpdateUsbNetwork() {
    const int64_t now = rc::NowNs();
    if (now - m_usbCheckedNs < 1'000'000'000LL) return;
    if (!m_usbCheckedNs && m_settings.usbCable) Platform::SetUsbNetwork(true);  // asked for at start
    m_usbCheckedNs = now;
    const Platform::UsbNetwork u = Platform::GetUsbNetwork();
    if (u.state == Platform::UsbNetwork::NotAllowed && m_settings.usbCable) {
        RC_LOGW("USB network not allowed; reverting usbCable setting");
        m_settings.usbCable = false;
        SaveSettings();
    }
    const bool changed = u.state != m_usbNetwork.state || u.handle != m_usbNetwork.handle || u.interface != m_usbNetwork.interface;
    m_usbNetwork = u;
    if (!changed) return;
    const uint32_t index = u.state == Platform::UsbNetwork::Connected && !u.interface.empty() ? if_nametoindex(u.interface.c_str()) : 0;
    RC_LOGI("USB network: state %d, interface %s (%u), %d kbps", int(u.state), u.interface.c_str(), index, u.kbps);
    m_discovery.SetUsbNetwork(index ? u.handle : 0, index);
}

void App::ConnectCloud(const CloudPc& pc) {
    m_reconnectAutoConnecting = false;  // ReconnectTick re-marks it only for auto-retry dispatches
    // If the PC is also on this network, prefer the direct path.
    for (const auto& lan : m_discovery.List()) {
        if (lan.serverId == pc.id) {
            ConnectLan(lan);
            return;
        }
    }
    const std::string serverId = pc.id;
    if (!PrepareSettingsSyncForPc(serverId, [&](HeadsetSettings& settings) {
            settings.lastPc = pc.id;
            return true;
        })) {
        RC_LOGW("Cloud connection aborted: settings persistence failed");
        return;
    }
    RC_LOGI("Connect requested: path=Cloud target='%s'", pc.name.c_str());
    m_haveLast = true;
    m_lastIsCloud = true;
    m_lastCloud = pc;
    EnterMode(Mode::Connecting);
    uint64_t generation;
    {
        std::lock_guard lock(m_netMutex);
        generation = ++m_cloudConnectionGeneration;
    }
    m_cloud.Connect(serverId, pc.name, [this, serverId, generation](bool ok, ConnectTarget target, std::string error) {
        auto wipeTarget = [&target] {
            if (!target.connectSecret.empty()) {
                rc::crypto::Wipe(target.connectSecret.data(), target.connectSecret.size());
                target.connectSecret.clear();
            }
            if (!target.sessionToken.empty()) {
                rc::crypto::Wipe(target.sessionToken.data(), target.sessionToken.size());
                target.sessionToken.clear();
            }
        };
        ScopeGuard targetGuard{wipeTarget};
        std::lock_guard lock(m_netMutex);
        if (generation != m_cloudConnectionGeneration) {
            wipeTarget();
            return;
        }
        if (!ok) {
            wipeTarget();
            m_controlQueue.push_back(json{{"type", "_connectFailed"}, {"error", error}, {"generation", generation}});
            return;
        }
        // Hand the target to the main thread (it owns the client lifecycle).
        json t{{"type", "_cloudTarget"},
               {"name", target.name},
               {"serverId", serverId},
               {"session", target.cloudSession},
               {"secret", target.connectSecret},
               {"token", target.sessionToken},
               {"generation", generation}};
        wipeTarget();
        json rendezvous = json::array(), locals = json::array();
        for (const auto& a : target.rendezvous) rendezvous.push_back(a.ToString());
        for (const auto& a : target.pcLocalAddrs) locals.push_back(a.ToString());
        t["rendezvous"] = rendezvous;
        t["locals"] = locals;
        m_controlQueue.push_back(std::move(t));
    });
}

// Called from window contents, i.e. while windows are being drawn: tearing the session
// down there would delete monitor windows mid-iteration. Do it at the start of the next frame.
void App::Disconnect() { m_disconnectRequested = true; }

void App::DisconnectNow() {
    m_disconnectRequested = false;
    m_retryUntil = 0;
    m_reconnectAutoConnecting = false;
    m_bgSinceNs = 0;
    m_bgVrPaused = false;
    {
        std::lock_guard lock(m_netMutex);
        ++m_cloudConnectionGeneration;
    }
    {
        std::lock_guard lock(m_poseMutex);
        m_heldPose.reset();
    }
    m_poseHoldNs = 0;
    m_poseWaitNs = 0;
    m_poseWaitLowNs = 0;
    m_poseWaitAtNs = 0;
    {
        std::lock_guard lock(m_trackingSentMutex);
        m_trackingSent.clear();
    }
    m_client.Disconnect();
    StopHmdLogPump();
    {
        // Drop stale control/haptic messages queued by the session we just closed while
        // preserving app-level cloud messages that outlive individual streams.
        std::lock_guard lock(m_netMutex);
        std::erase_if(m_controlQueue, [](const json& m) {
            if (!m.is_object()) return true;
            const auto it = m.find("type");
            if (it == m.end() || !it->is_string()) return true;
            const std::string& t = it->get_ref<const std::string&>();
            return t != "_cloudTokens" && t != "_cloudTarget" && t != "_connectFailed";
        });
    }
    m_mic.SetMonitorPlayer(nullptr);
    m_mic.Stop();
    m_audio.Stop();
    Platform::SetStreamingLocks(false);
    {
        std::map<uint8_t, std::shared_ptr<VideoDecoder>> oldDecoders;
        {
            std::lock_guard lock(m_decoderMutex);
            oldDecoders.swap(m_decoders);
            m_refChainBroken.clear();
        }
    }
    m_scene.ClearExternal();
    m_scene.ClearKept();
    for (auto& [id, ds] : m_desktopStreams) m_windows.Remove("monitor-" + std::to_string(id));
    m_desktopStreams.clear();
    std::erase_if(m_monitorLayers, [&](auto& entry) {
        m_monitorFresh.erase(entry.first);
        return m_xr.DestroySwapchain(entry.second);
    });
    m_monitorFresh.clear();
    m_xr.DestroySwapchain(m_vrSwapchain);
    for (auto& sc : m_vrEyeSwapchains) m_xr.DestroySwapchain(sc);
    m_vrSplitEyes = false;
    m_vrHasFrame = false;
    m_vrLatched = false;
    m_vrFrameIndex = 0;
    m_vrLatchNs = 0;
    m_vrNoPicture = 0;
    m_vrMeta = {};
    m_genQuota = {};
    m_genQuotaAnnounced = false;
    m_vrIdleTracker.Reset();
    m_vrState = "idle";
    // A new connection starts from nothing: nothing was left behind to stay away from.
    m_vrLeftByUser = false;
    m_vrOverlay = false;
    m_vrLastActive = -1e9f;
    m_serverInfo = json::object();
    m_serverStats = json::object();
    m_vrTargetMbps = 0.0;
    m_vrSharpenBitrateOk = true;
    m_fovCmpValid = false;
    m_fovCmpLastLogNs = 0;
    // The next PC may be an older one that never says: the keyboard's input method badge starts over.
    m_keyboard.SetPcImeState(kb::ImeMode::Unknown, "");
    // The diagnosis short code lives and dies with the session's server.info (the line above).
    m_client.SetDiagnosis("");
    for (auto& g : m_games) g.image.Destroy();
    m_games.clear();
    m_monitorsLaidOut = false;
    {
        std::lock_guard lock(m_decoderMutex);
        m_decoderRetryNs.clear();
        m_decoderFailStreak.clear();
        m_streamTenBit.clear();
        m_failedTierFloor.clear();
    }
    m_runtimeCodecFallback.clear();
    m_runtimeTenBitFallback = -1;
    m_motionFrameNs = 0;
    m_motionIntervalSmoothNs = 0;
    m_motionConsistent = false;
    m_vrLatchedDisplayNs = 0;
    ReleaseAllInputState(false);
    EnterMode(Mode::Home);
}

void App::ReleaseAllInputState(bool sendNetworkUp) {
    const bool canSend = sendNetworkUp && m_client.GetState() == StreamClient::State::Connected;
    auto releaseButton = [&](int buttonIndex) {
        if (canSend) {
            m_client.SendControl({{"type", rc::msg::kMouseButton}, {"button", buttonIndex}, {"down", false}});
        }
    };
    for (int h = 0; h < 2; h++) {
        auto& hs = m_handState[h];
        rv::ReleaseDesktopMouseButtons(hs, releaseButton);
        hs.menu = false;
        hs.menuHeld = 0.f;
        hs.menuLongFired = false;
        hs.primary = false;
        hs.secondaryHeld = 0.f;
        hs.chord = false;
        auto& r = m_rays[h];
        r.valid = false;
        r.triggerDown = false;
        r.triggerPressed = false;
        r.triggerReleased = false;
        r.gripDown = false;
        r.gripPressed = false;
        r.gripReleased = false;
        r.scroll = 0.f;
        r.push = 0.f;
        r.resize = 0.f;
    }
    m_abHeld = 0.f;
    m_gripsHeld = 0.f;
    m_sticksHeld = 0.f;
    m_sticksChord = false;
    m_r3Held = 0.f;
    m_r3Recentered = false;
    m_keyboard.CancelAllInput();
}

void App::StartScreenshotWatch() {
    m_screenshotThread = std::thread([this] {
        // inotify attaches to shared storage without complaint and then never fires:
        // the folder is a FUSE mount. Poll instead; a screenshot folder is small.
        // Where system screenshots land: PICO uses Pictures/Screenshots, Quest puts them
        // in Oculus/Screenshots, most other devices in DCIM/Screenshots. Watch them all.
        const char* dirs[] = {"/storage/emulated/0/Pictures/Screenshots", "/storage/emulated/0/DCIM/Screenshots",
                              "/storage/emulated/0/Oculus/Screenshots"};
        auto newest = [](const char* dir, std::string& name, int64_t& mtime, bool& opened) {
            opened = false;
            DIR* d = opendir(dir);
            if (!d) return false;
            opened = true;
            bool found = false;
            while (dirent* e = readdir(d)) {
                const std::string n = e->d_name;
                const bool image = n.size() > 5 && (n.rfind(".jpeg") == n.size() - 5 ||
                                                     n.rfind(".jpg") == n.size() - 4 ||
                                                     n.rfind(".png") == n.size() - 4);
                if (!image) continue;
                struct stat st{};
                if (fstatat(dirfd(d), e->d_name, &st, 0) != 0) continue;
                if (!found || st.st_mtime > mtime || (st.st_mtime == mtime && n > name)) {
                    name = n;
                    mtime = st.st_mtime;
                    found = true;
                }
            }
            closedir(d);
            return found;
        };
        // Start from what's already in the folders: a fresh app start must not replay history.
        std::string lastName;
        int64_t lastMtime = 0, lastSeenNs = 0;
        for (const char* dir : dirs) {
            std::string n;
            int64_t t = 0;
            bool opened = false;
            const bool found = newest(dir, n, t, opened);
            if (!opened) {
                if (errno == ENOENT)
                    RC_LOGI("Screenshot: %s doesn't exist yet", dir);
                else
                    RC_LOGW("Screenshot: can't open %s (errno %d) — is the storage permission granted?", dir, errno);
            } else if (!found)
                RC_LOGI("Screenshot: %s readable, no images in it yet", dir);
            if (found && (lastName.empty() || t > lastMtime || (t == lastMtime && n > lastName))) {
                lastName = std::string(dir) + "/" + n;
                lastMtime = t;
            }
        }
        RC_LOGI("Screenshot: polling %s, %s and %s", dirs[0], dirs[1], dirs[2]);
        std::string stuckName;  // a file that keeps refusing to be read whole
        int stuckCount = 0;
        while (!m_exit) {
            // Wake often enough to notice shutdown within ~100 ms.
            for (int i = 0; i < 12 && !m_exit; i++)
                std::this_thread::sleep_for(std::chrono::milliseconds(100));
            // One at a time: wait for the PC to confirm the last one before sending the next.
            if (m_shotSending) {
                if (rc::NowNs() - m_shotSendingSince < 20'000'000'000LL) continue;
                RC_LOGW("Screenshot: no confirmation after 20 s, sending the next one anyway");
                m_shotSending = false;
            }
            for (const char* dir : dirs) {
                std::string name;
                int64_t mtime = 0;
                bool opened = false;
                if (!newest(dir, name, mtime, opened)) continue;
                const std::string full = std::string(dir) + "/" + name;
                const bool isNew = mtime > lastMtime || (mtime == lastMtime && full > lastName);
                const bool fresh = !(full == lastName && rc::NowNs() - lastSeenNs < 2'000'000'000LL);
                if (!isNew || !fresh) continue;
                // Only remember the file once it has been read whole: the system capture
                // grows it for a moment, and a tick landing inside the write must not
                // mark the screenshot as handled before it ever went out.
                if (SendScreenshot(full, name)) {
                    lastName = full;
                    lastMtime = mtime;
                    lastSeenNs = rc::NowNs();
                    stuckName.clear();
                    stuckCount = 0;
                } else if (full == stuckName && ++stuckCount > 8) {
                    RC_LOGE("Screenshot: giving up on %s after repeated failures", name.c_str());
                    lastName = full;
                    lastMtime = mtime;
                    stuckName.clear();
                    stuckCount = 0;
                } else {
                    stuckName = full;
                }
            }
        }
    });
}

bool App::SendScreenshot(const std::string& path, const std::string& name) {
    if (!m_settings.autoSendScreenshots) {
        RC_LOGW("Screenshot: auto-send is off, not sending %s", name.c_str());
        return true;  // a decision, not a failure: don't keep retrying
    }
    struct stat before{};
    if (stat(path.c_str(), &before) != 0) {
        RC_LOGW("Screenshot: couldn't stat %s", name.c_str());
        return false;
    }
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        RC_LOGW("Screenshot: couldn't read %s", name.c_str());
        return false;
    }
    std::vector<uint8_t> data((std::istreambuf_iterator<char>(f)), std::istreambuf_iterator<char>());
    f.close();
    // A file that grew (or vanished) under us was caught mid-write; the next tick sees it done.
    struct stat after{};
    if (stat(path.c_str(), &after) != 0 || data.size() != size_t(after.st_size) || after.st_size == 0) {
        RC_LOGI("Screenshot: %s still being written (%zu of %lld bytes)", name.c_str(), data.size(),
                after.st_size > 0 ? (long long)after.st_size : (long long)before.st_size);
        return false;
    }
    if (m_client.SendQueueChunks() > 4096) {
        // The link is still draining earlier screenshots: defer rather than pile on.
        RC_LOGW("Screenshot: control queue backed up, deferring %s", name.c_str());
        return false;
    }
    RC_LOGI("Screenshot: sending %s (%zu bytes)", name.c_str(), data.size());
    m_shotSending = true;
    m_shotSendingSince = rc::NowNs();
    m_client.SendControl({{"type", "screenshot.begin"}, {"name", name}, {"size", data.size()}});
    // Paced: a screenshot may take a few seconds, but must not take the control channel from
    // the input and tracking messages that share it. The hex doubles the bytes on the wire, so
    // 600 KB/s of picture is about 10 Mbps there.
    constexpr double kBytesPerSecond = 600.0 * 1024.0;
    const int64_t started = rc::NowNs();
    size_t sent = 0;
    for (size_t off = 0; off < data.size(); off += 262144) {
        const size_t n = std::min<size_t>(262144, data.size() - off);
        m_client.SendControl({{"type", "screenshot.data"}, {"data", rc::HexEncode(data.data() + off, n)}});
        sent += n;
        const int64_t due = started + int64_t(double(sent) / kBytesPerSecond * 1e9);
        while (!m_exit && rc::NowNs() < due) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        if (m_exit) {
            m_shotSending = false;
            return false;
        }
    }
    m_client.SendControl({{"type", "screenshot.end"}, {"name", name}});
    return true;
}

void App::LaunchSteamVr() {
    m_client.SendControl({{"type", rc::msg::kLaunchSteamVr}});
    EnterMode(Mode::LaunchingVr);
}

void App::StopSteamVr() {
    // Only meaningful while the desktop is up and SteamVR is already running - the dock offers
    // it exactly then. The PC closes SteamVR and tells us through kVrState; we do not guess the
    // state here, because the PC is the one that knows whether the process really went away.
    if (m_client.GetState() != StreamClient::State::Connected) return;
    m_client.SendControl({{"type", rc::msg::kStopSteamVr}});
    RC_LOGI("Asked the PC to close SteamVR");
}

void App::LaunchGame(const std::string& id) {
    m_client.SendControl({{"type", rc::msg::kLaunchGame}, {"id", id}});
    EnterMode(Mode::LaunchingVr);
}

void App::ExitVr(bool byUser) {
    m_client.SendControl({{"type", rc::msg::kStopVr}});
    // A game that keeps running keeps reporting "running", and a stream restart reports
    // "waiting" and then "running" whenever it happens; none of that is a reason to pull
    // the user back in. When the user asks to leave, stay on the desktop until they ask to
    // go back (the dock's "Back to VR", the Games list and launching SteamVR all go through
    // EnterMode(LaunchingVr) and undo this). Leaving because the game ended is not a choice
    // and pins nothing.
    if (byUser) m_vrLeftByUser = true;
    // TASK-OPLOGIC-FIX-HMD-2026-11-22 §1.2: the pull-back itself is unchanged; leaving because
    // the game ended just says so now, instead of returning to the desktop without a word.
    if (!byUser) PostNotice(Tr("notice.gameStopped"));
    EnterMode(Mode::Desktop);
}

namespace {

constexpr float kHomeDistM = 1.50f;
constexpr float kHomeHeightNoMonM = -0.08f;
constexpr float kHomeHeightWithMonM = -0.14f;
constexpr float kStatsDistM = 1.40f;
constexpr float kStatsYawDeg = 28.f;
constexpr float kStatsHeightM = 0.22f;
constexpr float kNoticesDistM = 1.40f;
constexpr float kNoticesHeightM = 0.32f;
constexpr float kLaunchDistM = 1.35f;
constexpr float kLaunchHeightM = -0.14f;
constexpr float kOverlayDistM = 1.30f;
constexpr float kOverlayHeightM = -0.14f;
constexpr float kPanelGapM = 0.08f;

// R4: how far off the head's own up a reclined Recenter may still leave the screen. Lying down
// puts the head low and the screen high, and the world height difference the upright path keeps
// (so that sitting down and standing up does not move the picture) was then a metre or more -
// "recenter" landed the screen at the same steep angle it already had, the opposite of what the
// gesture asks for. 0.20 m at the ~1.5 m the screens sit at is about 7.6 degrees, so a deliberate
// small offset survives while the picture reads as level with the eyes.
constexpr float kReclinedRecenterHeightM = 0.20f;

// P12: the world height range SaveDesktopLayout remembers in the one global screenHeightM key.
// The old clamp was symmetric at 0.8 m, which truncated a reclined arrangement (head low, screen
// high) and then moved it on the next LayoutMonitors in the same session. The upper bound is the
// one that needed room: 1.5 m covers a screen at ceiling height over a lying head. The lower
// bound stays at -0.8 m on purpose - settings.cpp's load validator maps anything outside
// [-0.8, 1.5] to the -1.0 "unset" sentinel, and LayoutMonitors reads `screenHeightM >= -0.8f` as
// "a real height, not the sentinel", so widening downwards would make -1.0 m indistinguishable
// from "never set". The upper end needs no such argument: that validator (settings.cpp:198) spans
// [-0.8, 1.5], the same interval this clamp writes, so a saved 0.8..1.5 m is ACCEPTED at the next
// start and comes back as itself - widening the load side to match was UX P2-1, and the two have
// been the same interval since. Across restarts a reclined arrangement is carried by the per-screen
// desktopLayouts entry written at the same moment, which LayoutMonitors reads first. That entry is
// HEAD-RELATIVE, so what it bounds is not a world position at all but WindowManager::PlaceInFront's
// own triple - heightOffM in [-0.8, 1.5] m like this key, distM in [0.35, 15] m, yawDeg in +-180
// deg, roll in +-1.4 rad - and the 20 m in app/desktop_layout_logic.h is the curveRadius ceiling
// (kDesktopLayoutCurveMaxM), not a distance.
constexpr float kDesktopHeightSaveMinM = -0.8f;
constexpr float kDesktopHeightSaveMaxM = 1.5f;

bool IsFixedRoleWindow(const std::string& id) {
    return id == "keyboard" || id == "stats" || id == "notices" || id == "launch" ||
           id == "vr-overlay" || id.rfind("monitor-", 0) == 0;
}

float NearestVisibleMonitorFront(WindowManager& wm, const Pose& head) {
    float nearest = 10.f;
    for (const auto& up : wm.All()) {
        const Window* mw = up.get();
        if (!mw || !mw->visible || mw->removed || mw->kind != WindowKind::Video ||
            mw->id.rfind("monitor-", 0) != 0)
            continue;
        const float centerDist = Length(mw->pose.position - head.position);
        float curveBulge = 0.f;
        if (mw->curveRadius > 0.05f) {
            const float halfAng = std::min(0.5f * mw->widthM / mw->curveRadius, kPi * 0.49f);
            curveBulge = mw->curveRadius * (1.f - std::cos(halfAng));
        }
        nearest = std::min(nearest, centerDist - curveBulge);
    }
    return nearest;
}

Pose ComputeHomePose(WindowManager& wm, const Pose& head) {
    float menuDist = kHomeDistM;
    float menuHeight = kHomeHeightNoMonM;
    const float nearestMonitorFront = NearestVisibleMonitorFront(wm, head);
    if (nearestMonitorFront < 9.f) {
        menuDist = PanelDistanceInFrontOfMonitor(menuDist, nearestMonitorFront, 0.25f);
        menuHeight = kHomeHeightWithMonM;
    }
    return WindowManager::PlaceInFront(head, menuDist, 0.f, menuHeight, 0.f);
}

Window* PrimaryDesktopMonitor(WindowManager& windows,
                              const std::map<uint8_t, DesktopStreamInfo>* desktopStreams) {
    Window* primaryHidden = nullptr;
    if (desktopStreams) {
        for (const auto& [id, d] : *desktopStreams) {
            if (!d.primary) continue;
            Window* w = windows.Find("monitor-" + std::to_string(id));
            if (!w || w->removed || w->kind != WindowKind::Video) continue;
            if (w->visible) return w;
            if (!primaryHidden) primaryHidden = w;
        }
    }
    Window* monitor = nullptr;
    for (const auto& up : windows.All()) {
        Window* w = up.get();
        if (!w || w->removed || w->kind != WindowKind::Video || w->id.rfind("monitor-", 0) != 0) continue;
        if (!monitor || (!monitor->visible && w->visible)) monitor = w;
    }
    if (monitor && monitor->visible) return monitor;
    return primaryHidden ? primaryHidden : monitor;
}

// Picks a non-overlapping horizontal yaw slot around the user's forward gaze for secondary UI
// panels (e.g. settings/about/connect) so opening multiple panels never stacks them on top of
// home or each other.
float ChoosePanelYawDeg(WindowManager& wm, const Pose& head, const Window& target, float dist) {
    Vec3 fwd = head.Forward();
    // Feeds the shared gaze-pitch state exactly as this caller always has; the frame decision
    // below reads it back through rv::PlaceUsesHeadFrame() together with the shared reclined one.
    UpdateSteepHysteresis(std::fabs(fwd.y), SharedPlaceSteep());
    // R3: the free-slot search has to run in the SAME frame the panel is then placed in, or the
    // two disagree about which way "left" is. WindowManager::PlaceInFront and FaceTowards place
    // in the head's own frame when the gaze is steep OR the head is reclined, while this tested
    // the gaze pitch alone. A user lying on their side has a level gaze and a head rolled about
    // 90 degrees, so the slot was measured around the world's up and the panel was placed around
    // the head's: the slot that looked empty was on top of a panel that was already open.
    //
    // UX P1-1: PlaceUsesHeadFrame() reads TWO shared hysteresis states, and the call above only
    // wrote the first of them. The reclined one was merely read, which returns the PREVIOUS
    // frame's posture: every caller of this function (Recenter, and the per-frame panel pass at
    // the end of Recenter) runs ahead of WindowManager::Update, the only other place that state
    // is advanced. On the frame a user lies down the stale read is still "upright", so the slot
    // was measured around the world's up and then placed around the head's - the very
    // disagreement the paragraph above says must not happen. The review harness measured it: the
    // free-slot search picked up = (0,1,0) where the placement used (-0.83,0.56,0).
    // Feeding it here is safe because UpdateSharedPlaceReclined is idempotent for one sample
    // (ui/posture_logic.h), so WindowManager::Update's own per-frame feed is undisturbed, and it
    // is the same call PlaceInFront makes two frames' worth of state later - so the slot search
    // and the placement that follows now provably agree.
    rv::UpdateSharedPlaceReclined(rv::HeadUpDotWorldUp(head.orientation));
    const bool headFrame = rv::PlaceUsesHeadFrame();
    if (!headFrame) fwd.y = 0.f;
    fwd = Length(fwd) > 1e-4f ? Normalize(fwd) : Vec3{0.f, 0.f, -1.f};
    const Vec3 up = headFrame ? head.orientation.Rotate({0.f, 1.f, 0.f}) : Vec3{0.f, 1.f, 0.f};
    const Vec3 right = Normalize(Cross(fwd, up));

    constexpr float kRadToDeg = 180.f / kPi;
    const float targetW = target.widthM > 0.05f ? target.widthM : 0.85f;
    const float targetHalfDeg = (0.5f * targetW / std::max(0.5f, dist)) * kRadToDeg;
    const float gapDeg = (kPanelGapM / std::max(0.5f, dist)) * kRadToDeg;

    struct Span {
        float yawDeg;
        float halfDeg;
    };
    std::vector<Span> occupied;
    for (const auto& upWin : wm.All()) {
        const Window* other = upWin.get();
        if (!other || other == &target || !other->visible || other->removed || other->kind != WindowKind::Ui) continue;
        if (IsFixedRoleWindow(other->id)) continue;
        const Vec3 delta = other->pose.position - head.position;
        const float fwdComp = Dot(delta, fwd);
        const float rightComp = Dot(delta, right);
        const float planarDist = std::hypot(fwdComp, rightComp);
        if (planarDist < 0.25f) continue;
        const float otherYawDeg = std::atan2(rightComp, fwdComp) * kRadToDeg;
        const float otherW = other->widthM > 0.05f ? other->widthM : 0.85f;
        const float otherHalfDeg = (0.5f * otherW / planarDist) * kRadToDeg;
        occupied.push_back({otherYawDeg, otherHalfDeg});
    }

    auto overlapsAny = [&](float yawDeg) {
        for (const auto& s : occupied) {
            if (std::fabs(yawDeg - s.yawDeg) < targetHalfDeg + s.halfDeg + gapDeg) return true;
        }
        return false;
    };

    if (!overlapsAny(0.f)) return 0.f;
    const float stepDeg = std::clamp(2.f * targetHalfDeg + gapDeg, 26.f, 42.f);
    for (int ring = 1; ring <= 3; ++ring) {
        const float offset = std::min(75.f, float(ring) * stepDeg);
        if (!overlapsAny(+offset)) return +offset;
        if (!overlapsAny(-offset)) return -offset;
    }
    return 36.f;
}

// ---------------------------------------------------------------------------
// R7b: the per-screen desktop arrangement. app/desktop_layout_logic.h holds the shape, the
// bounds and the JSON round trip; these two are only the wiring between it and the live windows.
// ---------------------------------------------------------------------------

// Reads back one screen's remembered window, or nullptr when there is no entry for that stream
// id or the entry could not be used. LayoutMonitors falls back to the arc for exactly those
// screens, so a settings.json from before the key - or one entry corrupted inside it - lays out
// as it always did. Stops at the first match: DesktopLayoutsFromJson already drops duplicates.
const rv::DesktopWindowLayout* FindRememberedDesktopLayout(
    const std::vector<rv::DesktopWindowLayout>& layouts, int streamId) {
    for (const rv::DesktopWindowLayout& l : layouts)
        if (l.streamId == streamId) return rv::DesktopWindowLayoutUsable(l) ? &l : nullptr;
    return nullptr;
}

// Writes the arrangement down: one entry per streamed monitor window that still exists, in
// stream-id order (m_desktopStreams is a std::map, so both the order and the file are stable
// across saves).
//
// UX P1-2: an entry is HEAD-RELATIVE, not a world pose. It stores the (yawDeg, distM,
// heightOffM) triple WindowManager::PlaceInFront consumes, so restoring is one call in the same
// coordinates the arc branch of LayoutMonitors uses. The world pose this replaced said nothing
// about where the picture was relative to the person: the review measured it restoring 40.6 deg
// off the gaze at the desk it was saved at, and BEHIND the user (174 deg off) once they had
// turned around - while the arc branch it was mixed with put a new screen 5.7 deg off. See the
// header comment of app/desktop_layout_logic.h.
//
// The frame the triple is measured in is derived here exactly the way PlaceInFront derives it
// (ui/window.cpp:162 and :167), so a capture and the restore that reads it back cannot disagree
// about which frame they are in. Both calls are idempotent for one sample, so deriving the frame
// here does not disturb any other placement in the frame.
//
// Every entry goes through SanitizeDesktopWindowLayout; one that cannot be used at all - a window
// with no horizontal direction from the head, or a pose that is not finite - is dropped rather
// than clamped, so a corrupt window cannot push a nonsense placement into the settings file.
std::vector<rv::DesktopWindowLayout> CaptureDesktopWindowLayouts(
    WindowManager& wm, const std::map<uint8_t, DesktopStreamInfo>& streams, const Pose& head) {
    const bool headFrame = rv::PlaceInHeadFrame(
        UpdateSteepHysteresis(std::fabs(head.Forward().y), SharedPlaceSteep()),
        rv::UpdateSharedPlaceReclined(rv::HeadUpDotWorldUp(head.orientation)));
    rv::DesktopHeadFrame frame;
    frame.position = {head.position.x, head.position.y, head.position.z};
    frame.forward = {head.Forward().x, head.Forward().y, head.Forward().z};  // unflattened on purpose
    frame.up = {head.Up().x, head.Up().y, head.Up().z};
    frame.headFrame = headFrame;
    std::vector<rv::DesktopWindowLayout> out;
    for (const auto& [id, d] : streams) {
        (void)d;
        const Window* w = wm.Find("monitor-" + std::to_string(id));
        if (!w || w->removed || w->kind != WindowKind::Video) continue;
        const rv::DesktopVec3 winPos = {w->pose.position.x, w->pose.position.y, w->pose.position.z};
        const rv::DesktopWindowLayout l =
            rv::CaptureDesktopLayoutFromPoses(int(id), frame, winPos, w->widthM, w->curveRadius, w->roll);
        if (!rv::DesktopWindowLayoutUsable(l)) continue;
        out.push_back(rv::SanitizeDesktopWindowLayout(l));
    }
    return out;
}

}  // namespace

Pose App::PlaceKeyboard() {
    // The desktop window is what the keyboard sits under, now that the taskbar is gone.
    const Window* monitor = PrimaryDesktopMonitor(m_windows, &m_desktopStreams);
    if (!monitor || !monitor->visible) return m_keyboard.PlaceInFront(m_head);
    return m_keyboard.PlaceInFront(m_head, &monitor->pose, monitor->HeightM(), 0.05f);
}

const Window* KeyboardAnchor(WindowManager& windows,
                             const std::map<uint8_t, DesktopStreamInfo>* desktopStreams) {
    if (Window* monitor = PrimaryDesktopMonitor(windows, desktopStreams); monitor && monitor->visible) return monitor;
    return windows.Find("home");
}

void App::SaveKeyboardPose() {
    Window* kb = m_windows.Find("keyboard");
    const Window* anchor = KeyboardAnchor(m_windows, &m_desktopStreams);
    if (!kb || !anchor || anchor->id.rfind("monitor-", 0) != 0) return;
    const Pose local = anchor->pose.Inverse() * kb->pose;
    if (!std::isfinite(local.position.x) || !std::isfinite(local.position.y) || !std::isfinite(local.position.z)) return;
    const float localLen = Length(local.position);
    if (!(localLen <= 8.f)) return;
    const Quat q = Normalize(local.orientation);
    m_settings.keyboardPoseSaved = true;
    m_settings.keyboardPoseMonitorAnchored = true;
    m_settings.keyboardLocalX = local.position.x;
    m_settings.keyboardLocalY = local.position.y;
    m_settings.keyboardLocalZ = local.position.z;
    m_settings.keyboardLocalQx = q.x;
    m_settings.keyboardLocalQy = q.y;
    m_settings.keyboardLocalQz = q.z;
    m_settings.keyboardLocalQw = q.w;
    m_settings.keyboardRoll = std::isfinite(kb->roll) ? kb->roll : 0.f;
    SaveSettings();
    RC_LOGI("Keyboard pose saved");
}

void App::ClearKeyboardPose() {
    if (!m_settings.keyboardPoseSaved) return;
    m_settings.keyboardPoseSaved = false;
    SaveSettings();
}

void App::PlaceOrRestoreKeyboard(Window* keyboard) {
    if (!keyboard) return;
    const Window* anchor = KeyboardAnchor(m_windows, &m_desktopStreams);
    if (m_settings.keyboardPoseSaved && anchor && anchor->id.rfind("monitor-", 0) == 0) {
        Pose local;
        local.position = {m_settings.keyboardLocalX, m_settings.keyboardLocalY, m_settings.keyboardLocalZ};
        local.orientation = Normalize(Quat{m_settings.keyboardLocalQx, m_settings.keyboardLocalQy,
                                           m_settings.keyboardLocalQz, m_settings.keyboardLocalQw});
        // Gaze first, the remembered pose as the fallback. Summoning the keyboard while
        // reclining used to drop it wherever it had last been dragged, however far off the
        // current view that was, and the only way back was to reach that far keyboard's own
        // recenter key. When the remembered spot is more than 45 deg away from the gaze
        // SIDEWAYS, more than 25 deg away from it UP OR DOWN, or further than 2.5 m
        // (keyboard_summon_logic.h), place it fresh in front of the eyes instead.
        //
        // UX P2-5: the test is anisotropic, so it needs the head's own right and up axes as well
        // as its gaze. One cone around the gaze could not tell the two directions apart, and they
        // are not equally reachable: a keyboard 26.6 deg BELOW the eyes (0.4 m down at 0.8 m
        // forward) is under the desk edge and out of the hands' way, while one 26.6 deg to the
        // SIDE is perfectly reachable. The old symmetric 45 deg rule restored the first and
        // relocated the second - exactly backwards.
        //
        // The memory is deliberately NOT cleared: the old posture still gets the old placement
        // back, and dragging the fresh one re-saves it through the existing "save on drag end /
        // save on hide" path.
        const Vec3 gaze = m_head.Forward();
        const Vec3 headRight = m_head.Right();
        const Vec3 headUp = m_head.Up();
        const KeyboardSummonFrame summonFrame{m_head.position.x, m_head.position.y, m_head.position.z,
                                              gaze.x,            gaze.y,            gaze.z,
                                              headRight.x,       headRight.y,       headRight.z,
                                              headUp.x,          headUp.y,          headUp.z};
        auto rememberedOffView = [&](const Vec3& remembered) {
            const KeyboardSummonReason reason =
                ClassifyKeyboardSummon(summonFrame, remembered.x, remembered.y, remembered.z);
            if (reason == KeyboardSummonReason::kInView) return false;
            RC_LOGI("Keyboard summon: remembered pose %s (%.2f m from the head), placing it in front of the view",
                    KeyboardSummonReasonName(reason), Length(remembered - m_head.position));
            return true;
        };
        if (!m_settings.keyboardPoseMonitorAnchored && anchor->id.rfind("monitor-", 0) == 0) {
            // Older saves were relative to the taskbar under the desktop. Move that pose onto the
            // desktop window so the keyboard stays where the user left it.
            constexpr float kOldDockHeightM = 0.84f * 112.f / 1000.f;
            const float y = -(anchor->HeightM() * 0.5f + 0.03f + kOldDockHeightM * 0.5f);
            Pose dockPose = anchor->pose;
            dockPose.position = anchor->pose.Transform({0.f, y, 0.015f});
            if (rememberedOffView((dockPose * local).position)) {
                // Migrate the legacy pose on a later summon, once it is in view: saving now
                // would overwrite the memory with this fresh placement.
                keyboard->roll = 0;
                keyboard->pose = PlaceKeyboard();
                return;
            }
            keyboard->pose = dockPose * local;
            keyboard->roll = m_settings.keyboardRoll;
            m_settings.keyboardPoseMonitorAnchored = true;
            SaveKeyboardPose();
            return;
        }
        if (rememberedOffView((anchor->pose * local).position)) {
            keyboard->roll = 0;
            keyboard->pose = PlaceKeyboard();
            return;
        }
        keyboard->pose = anchor->pose * local;
        keyboard->roll = m_settings.keyboardRoll;
        return;
    }
    keyboard->roll = 0;
    keyboard->pose = PlaceKeyboard();
}

void App::PullKeyboardToView() {
    // When the PC touch keyboard is preferred and the link is up there is no built-in panel to
    // pull to view, so this entry summons the PC keyboard through the same routing as the others.
    if (m_settings.usePcKeyboard && m_client.GetState() == StreamClient::State::Connected) {
        TogglePcKeyboard();
        return;
    }
    Window* kb = m_windows.Find("keyboard");
    if (!kb) return;
    // The zero-threshold escape hatch from a remembered pose the user can no longer reach:
    // a button in the menus and the quick bar calls this, so no aiming at a far keyboard and
    // no digging through the settings page. Works in Desktop and in VR alike.
    //
    // Re-show directly instead of through ToggleWindow: that path would run PlaceOrRestoreKeyboard
    // and its hide-time save paths, and this pull deliberately overrides the remembered pose. The
    // show bookkeeping (immediate visibility, redraw request, m_placed) is kept here, because "pull to
    // the view" always means in front of the eyes - even when the remembered pose happened to be
    // inside the 45 deg sideways / 25 deg up-down / 2.5 m window PlaceOrRestoreKeyboard restores.
    if (!kb->visible) {
        kb->visible = true;
        kb->appear = 1;
        kb->needsRedraw = true;
    }
    kb->roll = 0;  // a fresh placement must not inherit the tilt of the posture it was saved in
    kb->pose = PlaceKeyboard();
    m_placed.insert("keyboard");
    // The memory is deliberately left alone, exactly like the gaze-first summon above. This
    // spot becomes the remembered one through the paths that already exist: SaveKeyboardPose
    // on drag end (UpdateInput) and on hide (ToggleWindow), so the next summon restores it.
    const float dist = Length(kb->pose.position - m_head.position);
    RC_LOGI("Keyboard pulled to the view (%.2f m from the head, memory kept)", dist);
}

void App::SummonKeyboard() {
    if (m_settings.usePcKeyboard && m_client.GetState() == StreamClient::State::Connected) TogglePcKeyboard();
    else ToggleWindow("keyboard");
    if (m_settings.haptics) m_input.Vibrate(0, 0.25f, 0.02f);
}

void App::RememberDesktopDragPoses() {
    m_dockDragLink.rest.clear();
    m_dockDragLink.active = false;
    m_dockDragLink.followers.clear();
    m_dockDragLink.anchorId.clear();
}

void App::BeginDesktopDragLink(const Window* anchor) {
    // Without the taskbar, each desktop window moves by itself.
    (void)anchor;
    m_dockDragLink.active = false;
    m_dockDragLink.followers.clear();
    m_dockDragLink.anchorId.clear();
}

void App::ApplyDesktopDragLink(const Window* anchor) {
    if (!m_dockDragLink.active || !anchor || anchor->id != m_dockDragLink.anchorId) return;
    for (const auto& rel : m_dockDragLink.followers) {
        Window* w = m_windows.Find(rel.id);
        if (!w) continue;
        w->pose.position = anchor->pose.position + anchor->pose.orientation.Rotate(rel.localPos);
        w->pose.orientation = anchor->pose.orientation * rel.localRot;
    }
}

void App::SaveDesktopLayout(const Window* monitor) {
    if (!monitor) return;
    const Vec3 delta = monitor->pose.position - m_head.position;
    m_settings.screenDistance = std::clamp(Length(delta), 0.5f, 15.f);
    m_settings.screenWidthM = std::clamp(monitor->widthM, 0.4f, 6.f);
    // P12: the upper bound is wider than the lower one, and kDesktopHeightSaveMaxM says why. A
    // reclined user's screen sits ABOVE a low head; truncating that to 0.8 m moved the screen on
    // the next layout pass inside the same session.
    m_settings.screenHeightM = std::clamp(delta.y, kDesktopHeightSaveMinM, kDesktopHeightSaveMaxM);
    // R7b: the triple above is only the fallback for a screen with no entry of its own now. Every
    // streamed window goes with it - its own pose, width, curve and tilt - so a stack, a second
    // row or a portrait screen turned sideways comes back as the user left it instead of on the
    // default arc. Captured here, on the drag-end path, which is the one moment the arrangement
    // is known to be what the user wanted, and captured whole so a screen placed earlier in the
    // session is not forgotten when a later one is dragged. Guarded on there being streams: if the
    // last one was dropped in the same frame this drag ended, an empty capture would wipe an
    // arrangement the user is still using.
    size_t remembered = 0;
    if (!m_desktopStreams.empty()) {
        std::vector<rv::DesktopWindowLayout> layouts =
            CaptureDesktopWindowLayouts(m_windows, m_desktopStreams, m_head);
        remembered = layouts.size();
        m_settings.desktopLayouts = std::move(layouts);
    }
    SaveSettings();
    RC_LOGI("Desktop layout saved: %s dist %.2f m width %.2f m height %.2f m",
            monitor->id.c_str(), m_settings.screenDistance, m_settings.screenWidthM, m_settings.screenHeightM);
    if (remembered > 0)
        RC_LOGI("Desktop windows remembered: %zu entries for %zu streams", remembered,
                m_desktopStreams.size());
}

void App::Recenter() {
    // Keep the desktop the user already sized and placed. Re-laying monitors out here
    // put every screen back on the default arc and default width.
    Window* anchor = nullptr;
    for (auto& [id, d] : m_desktopStreams) {
        Window* w = m_windows.Find("monitor-" + std::to_string(id));
        // VR recenter must not move hidden desktop monitors via the arc fallback below; they stay
        // where the user left them until the desktop is shown again.
        if (!w || !w->visible || m_mode != Mode::Desktop) continue;
        if (!anchor || d.primary) anchor = w;
        if (d.primary) break;
    }
    if (anchor) {
        const Pose anchorPose = anchor->pose;
        const Vec3 fromHead = anchorPose.position - m_head.position;
        // R4: upright, Recenter keeps the world height difference, so that sitting down and
        // standing up does not move the picture (the reason this branch exists at all). Reclined,
        // that difference is exactly what has to go: the head is low and the screen is high, so
        // keeping it recentered the screen to the same steep angle it already had. Measured along
        // the head's own up instead - which is also the axis PlaceInFront offsets along when it
        // places in the head frame - and clamped, so the picture drops to level with the eyes.
        //
        // UX P1-1: the flag is FED here, not merely read. The old comment claimed
        // "WindowManager::Update fed it this frame", which was false: both call sites of this
        // function - the space-generation change in UpdateFrame and the R3 long press in
        // UpdateInput - run BEFORE the m_windows.Update() that advances the shared state, so a
        // bare read returned the previous frame's posture. On the frame a user lies back down
        // that is still "reclined", which takes the head-up branch for an upright head and drops
        // the screen by the whole eye-to-screen height difference. The review harness measured a
        // 0.80 m drop on exactly that transition frame - and Recenter then PERSISTS the dropped
        // pose through the capture below, so it survived the frame that caused it.
        // UpdateSharedPlaceReclined is idempotent for one sample (ui/posture_logic.h), so feeding
        // it here cannot disturb the per-frame feed in WindowManager::Update, and it is the same
        // call PlaceInFront makes four lines down, so the branch chosen here and the frame
        // PlaceInFront picks can no longer disagree.
        const bool reclined = rv::UpdateSharedPlaceReclined(rv::HeadUpDotWorldUp(m_head.orientation));
        // A steep but not reclined gaze also lands in the head frame (PlaceInHeadFrame(steep,
        // reclined)), so its height leg must be projected onto the same head-up axis PlaceInFront
        // offsets along; the old code mixed a world-y height with a full 3D length there and put
        // the screen at the wrong angle. In that frame the distance is the perpendicular leg;
        // upright keeps the original world-y height and the full 3D length, reclined keeps its own
        // clamped head-up projection.
        const bool headFrame = rv::PlaceInHeadFrame(
            UpdateSteepHysteresis(std::fabs(m_head.Forward().y), SharedPlaceSteep()), reclined);
        const Vec3 upAxis = headFrame ? m_head.Up() : Vec3{0, 1, 0};
        const float worldDy = anchorPose.position.y - m_head.position.y;
        const float heightLeg = Dot(fromHead, upAxis);
        const float height = reclined
                                 ? std::clamp(heightLeg, -kReclinedRecenterHeightM, kReclinedRecenterHeightM)
                                 : (headFrame ? heightLeg : worldDy);
        const float dist = (headFrame && !reclined)
            ? std::max(0.35f, std::sqrt(std::max(0.f, Dot(fromHead, fromHead) - heightLeg * heightLeg)))
            : std::max(0.35f, Length(fromHead));
        const Pose desired = WindowManager::PlaceInFront(m_head, dist, 0.f, height, 0.f);
        const Quat rot = desired.orientation * anchorPose.orientation.Conjugate();
        auto follow = [&](Window* w) {
            if (!w) return;
            w->pose.position = desired.position + rot.Rotate(w->pose.position - anchorPose.position);
            w->pose.orientation = rot * w->pose.orientation;
        };
        for (auto& [id, d] : m_desktopStreams) follow(m_windows.Find("monitor-" + std::to_string(id)));
        follow(m_windows.Find("keyboard"));
        RC_LOGI("Desktop recenter: kept arrangement, anchor %s dist %.2f m width %.2f m",
                anchor->id.c_str(), dist, anchor->widthM);
        if (reclined)
            RC_LOGI("Desktop recenter reclined: world dy %.2f m became head-up %.2f m (limit %.2f m)",
                    double(fromHead.y), double(height), double(kReclinedRecenterHeightM));
        // R7b: every monitor window just moved as a piece, so the remembered arrangement describes
        // a placement that no longer exists. Re-capture it here or the next connection restores
        // where the screens were BEFORE this recenter - which is also what a headset recenter (a
        // new space generation, one of the paths that calls this) would otherwise leave behind in
        // the settings file. The capture is head-relative (UX P1-2) and is taken with the same
        // m_head this function just placed against, after the placement and before the save, so
        // what is written is exactly what the wearer is looking at.
        m_settings.desktopLayouts = CaptureDesktopWindowLayouts(m_windows, m_desktopStreams, m_head);
        SaveSettings();
    } else if (m_mode == Mode::Desktop) {
        LayoutMonitors(true);
    }
    LayoutHome(true);
    if (Window* kb = m_windows.Find("keyboard"); kb && kb->visible) {
        // A keyboard the user already placed stays with the desktop arrangement.
        if (m_settings.keyboardPoseSaved) PlaceOrRestoreKeyboard(kb);
        else {
            kb->roll = 0;
            kb->pose = PlaceKeyboard();
        }
        m_placed.insert("keyboard");
    }
    if (Window* stats = m_windows.Find("stats"); stats && stats->visible) {
        stats->pose = WindowManager::PlaceInFront(m_head, kStatsDistM, kStatsYawDeg, kStatsHeightM, 0);
        m_placed.insert("stats");
    }
    if (Window* notices = m_windows.Find("notices"); notices && notices->visible) {
        notices->pose = WindowManager::PlaceInFront(m_head, kNoticesDistM, 0, kNoticesHeightM, 0);
        m_placed.insert("notices");
    }
    if (Window* launch = m_windows.Find("launch"); launch && launch->visible) {
        launch->pose = WindowManager::PlaceInFront(m_head, kLaunchDistM, 0, kLaunchHeightM, 0);
        m_placed.insert("launch");
    }
    if (Window* ov = m_windows.Find("vr-overlay"); ov && ov->visible) {
        ov->pose = WindowManager::PlaceInFront(m_head, kOverlayDistM, 0, kOverlayHeightM, 0);
        m_placed.insert("vr-overlay");
    }
    for (const auto& up : m_windows.All()) {
        Window* w = up.get();
        if (!w || !w->visible || w->removed || w->kind != WindowKind::Ui) continue;
        if (w->id == "home" || IsFixedRoleWindow(w->id)) continue;
        float menuDist = kHomeDistM;
        float menuHeight = kHomeHeightNoMonM;
        const float nearestMonitorFront = NearestVisibleMonitorFront(m_windows, m_head);
        if (nearestMonitorFront < 9.f) {
            menuDist = PanelDistanceInFrontOfMonitor(menuDist, nearestMonitorFront, 0.25f);
            menuHeight = kHomeHeightWithMonM;
        }
        const float yawDeg = ChoosePanelYawDeg(m_windows, m_head, *w, menuDist);
        w->pose = WindowManager::PlaceInFront(m_head, menuDist, yawDeg, menuHeight, 0);
        m_placed.insert(w->id);
    }
}

void App::UpdateScreenShape(float previousDistance) {
    const float distance = m_settings.screenDistance;
    const float distScale = distance / std::max(0.2f, previousDistance);
    for (auto& [id, d] : m_desktopStreams) {
        Window* w = m_windows.Find("monitor-" + std::to_string(id));
        if (!w) continue;
        w->curveRadius = m_settings.curvature > 0.02f ? distance / std::max(0.05f, m_settings.curvature) : 0.f;
#ifdef RINCAST_PICO_LEGACY
        w->layerBacked = false;
#else
        w->layerBacked = m_settings.sharpLayers && (w->curveRadius == 0 || m_xr.CylinderLayers());
#endif
        if (distance != previousDistance) {
            // Slide along the line from the head, so the arrangement keeps its shape.
            const Vec3 from = w->pose.position - m_head.position;
            w->pose.position = m_head.position + from * distScale;
            w->widthM = std::clamp(w->widthM * distScale, 0.4f, 12.f);
        }
    }
    if (distance != previousDistance && m_settings.screenWidthM > 0.05f) {
        m_settings.screenWidthM = std::clamp(m_settings.screenWidthM * distScale, 0.4f, 6.f);
    }
    // R7b: the curve and distance sliders reshape the monitor windows themselves, and the Desktop
    // page that drives this saves the settings straight afterwards - so the remembered per-screen
    // arrangement has to be rewritten here too, or the next connection would restore the curve and
    // the distance from before the slider moved and quietly undo it. Guarded on there being
    // streams: this page is reachable while nothing is connected, and capturing an empty set would
    // wipe an arrangement remembered from the last session. In memory only, because the caller
    // owns the SaveSettings() for this path (writing the file once per slider frame would not do).
    if (!m_desktopStreams.empty())
        m_settings.desktopLayouts = CaptureDesktopWindowLayouts(m_windows, m_desktopStreams, m_head);
    PullPanelsInFrontOfMonitors();
}

void App::PullPanelsInFrontOfMonitors() {
    if (m_mode != Mode::Desktop) return;
    const float front = NearestVisibleMonitorFront(m_windows, m_head);
    if (!(front < 9.f)) return;
    auto pull = [&](const char* id, float clearance) {
        Window* w = m_windows.Find(id);
        if (!w || !w->visible) return;
        const float dist = Length(w->pose.position - m_head.position);
        if (dist + 0.02f < front) return;
        const float want = PanelDistanceInFrontOfMonitor(dist, front, clearance);
        const Vec3 dir = dist > 1e-3f ? (w->pose.position - m_head.position) * (1.f / dist) : m_head.Forward() * -1.f;
        w->pose.position = m_head.position + dir * want;
    };
    pull("home", 0.25f);
    pull("keyboard", 0.20f);
}

void App::ResetDesktopLayout() {
    // The screens go back to the default arc with no memory to restore (LayoutMonitors' arc
    // branch also levels their roll), and the panels come forward so the relaunched arrangement
    // cannot bury them behind a monitor. UpdateScreenShape is deliberately NOT called: it would
    // rescale the just-cleared memory back from the current windows and double-scale the width.
    m_settings.desktopLayouts.clear();
    m_settings.screenDistance = 1.51f;
    m_settings.screenWidthM = 1.53f;
    m_settings.screenHeightM = 0.15f;
    LayoutMonitors(true);
    PullPanelsInFrontOfMonitors();
}

void App::RetryConnection() {
    if (!m_haveLast) return;
    m_problem.clear();
    if (m_lastIsCloud) {
        ConnectCloud(m_lastCloud);
        return;
    }
    if (!m_lastLan.serverId.empty()) {
        for (const auto& pc : m_discovery.List()) {
            if (pc.serverId == m_lastLan.serverId) {
                m_lastLan = pc;
                break;
            }
        }
    }
    ConnectLan(m_lastLan);
}

// A connection that dropped by itself gets a 60 s window of paced attempts before
// the user has to act. Attempt #1 fires on the next tick after the drop; an attempt
// still handshaking when the window closes keeps Reconnecting() until it finishes.
void App::ReconnectTick() {
    if (!rc::ReconnectShouldAttempt(m_retryUntil, m_lastRetry, m_time)) return;
    m_lastRetry = m_time;
    m_retryAttempt++;
    RetryConnection();
    m_reconnectAutoConnecting = (m_mode == Mode::Connecting);
}

void App::SetManualPc(const std::string& address) {
    m_settings.manualPc = address;
    SaveSettings();
    rc::NetAddress a;
    if (rc::NetAddress::Parse(address, rc::kDiscoveryPort, a)) m_discovery.AddProbeTarget(a);
}

float App::TimeOnHomeWithoutPcs(bool noPcs) {
    if (!noPcs) m_noPcsSince = -1;
    else if (m_noPcsSince < 0) m_noPcsSince = m_time;
    return noPcs ? m_time - m_noPcsSince : 0;
}

void App::ApplyAccessibility() {
    theme::SetHighContrast(m_settings.highContrast);
    for (const auto& w : m_windows.All()) {
        if (w->kind == WindowKind::Ui && !w->twoHands) {  // (the keyboard has its own size, from its resize corner)
            if (w->baseWidthM <= 0) w->baseWidthM = w->widthM;
            w->widthM = w->baseWidthM * std::min(m_settings.uiScale, 1.3f);
            w->needsRedraw = true;
        }
    }
}

std::string App::UpdateTag() const {
    std::lock_guard<std::mutex> lk(m_updateMutex);
    return m_updateTag;
}

void App::CheckForUpdate() {
    if (m_updateState.load(std::memory_order_acquire) == static_cast<int>(update::State::Checking)) return;
    if (m_updateThread.joinable()) m_updateThread.join();
    m_updateState.store(static_cast<int>(update::State::Checking), std::memory_order_release);
    m_updateThread = std::thread([this] {
        const HttpResult r = Platform::Http("GET", update::kLatestReleaseApi, "", "", 8000);
        update::ReleaseInfo info;
        int next = static_cast<int>(update::State::Failed);
        if (r.status == 200 && update::ParseLatestRelease(r.body, info)) {
            next = update::IsNewerVersion(kVersion, info.tag)
                       ? static_cast<int>(update::State::Available)
                       : static_cast<int>(update::State::UpToDate);
        }
        {
            std::lock_guard<std::mutex> lk(m_updateMutex);
            m_updateTag = info.tag;
            m_updateUrl = info.url;
        }
        m_updateState.store(next, std::memory_order_release);
    });
}

void App::OpenUpdatePage() {
    std::string url;
    {
        std::lock_guard<std::mutex> lk(m_updateMutex);
        url = m_updateUrl;
    }
    if (!url.empty()) Platform::OpenUrl(url);
}

void App::SendKey(uint16_t vk, bool down) { m_client.SendControl({{"type", rc::msg::kKey}, {"vk", vk}, {"down", down}}); }

void App::TogglePcKeyboard() {
    RC_LOGI("Keyboard: asked the PC to show or hide its touch keyboard");
    m_client.SendControl({{"type", rc::msg::kPcKeyboard}});
}

void App::SendText(const std::string& text) { m_client.SendControl({{"type", rc::msg::kText}, {"text", text}}); }

void App::PostNotice(const std::string& text, const std::string& level, const std::string& action) {
    // An error, or one with something to do, stays until it's answered.
    m_notices.push_back({text, level, action, 0, !action.empty() || level == "error" ? 3600.f : level == "warning" ? 10.f : 6.f});
    if (m_settings.readAloud) Platform::Speak(text);
    while (m_notices.size() > 3) m_notices.pop_front();
    ToggleWindow("notices", true);
}

void App::DismissNotice() {
    if (!m_notices.empty()) m_notices.pop_back();
    if (m_notices.empty()) ToggleWindow("notices", false);
}

const Texture& App::EnvironmentThumbnail(const std::string& key) {
    auto it = m_envThumbnails.find(key);
    if (it != m_envThumbnails.end()) return it->second;
    Texture& t = m_envThumbnails[key];
    // Passthrough intentionally has no preview asset (tile renders plain).
    if (key == "passthrough") return t;
    std::vector<uint8_t> bytes;
    if (m_assets.Read(("ui/env-" + key + ".png").c_str(), bytes)) LoadImageTexture(bytes, 4, true, true, t);
    return t;
}

void App::RunAction(const std::string& action) {
    if (action == "vr.retry") {
        LaunchSteamVr();
    } else if (action == "vr.restartSteamVR") {
        m_client.SendControl({{"type", action}});
        EnterMode(Mode::LaunchingVr);
    } else if (action == "app.storage") {
        Platform::OpenStorageSettings();
    } else if (!action.empty()) {
        m_client.SendControl({{"type", action}});
    }
}

void App::RequestGames() {
    m_gamesRequestedAt = m_time;
    m_gamesAnswered = false;
    m_client.SendControl({{"type", rc::msg::kListGames}});
}

void App::RequestGameImage(GameInfo& g) {
    if (g.imageRequested || !g.hasImage) return;
    g.imageRequested = true;
    m_client.SendControl({{"type", "games.image"}, {"id", g.id}});
}

std::string App::VrStateText() const {
    if (m_vrState == "launching") return m_vrProducer == "openxr" ? Tr("vrState.startingGame") : Tr("vrState.startingSteamvr");
    if (m_vrState == "running") return m_vrApp.empty() ? Tr("vrState.running") : m_vrApp;
    if (m_vrState == "error") return Tr("vrState.error");
    return Tr("vrState.ready");
}

bool App::IsVisible(const std::string& id) {
    Window* w = m_windows.Find(id);
    return w && w->visible;
}

void App::ToggleWindow(const std::string& id) {
    Window* w = m_windows.Find(id);
    if (!w) return;
    // A visible panel that ended up far off the gaze (past ~56 deg, i.e. Dot < 0.55) is re-placed
    // instead of hidden, so pressing the key again brings it back rather than losing it behind
    // you. The hide + re-show is only the mechanism: the re-show runs the placement again.
    //
    // For the keyboard that placement is PlaceOrRestoreKeyboard, whose own test is now the
    // anisotropic one (45 deg sideways / 25 deg up-down / 2.5 m, keyboard_summon_logic.h). The
    // two still nest in the direction that matters, but it is no longer the trivial "45 < 56"
    // comparison it was, so here is the derivation. Write the offset's components in the head
    // frame as (fwd, right, up) with fwd = cos(theta) at a total angle theta off the gaze. Both
    // summon limits are missed only while |right| <= tan(45) * fwd AND |up| <= tan(25) * fwd, so
    // sin^2(theta) <= fwd^2 * (1 + tan^2(25)) and tan(theta) <= sqrt(1 + tan^2(25 deg)) = 1.1034,
    // i.e. theta <= 47.8 deg. Past 47.8 deg at least one of the two limits is necessarily
    // exceeded, and a pose behind the head (fwd < 0) exceeds the horizontal one outright. The
    // gate fires at 56.6 deg, comfortably past that, so anything reaching this branch does get
    // placed fresh and the keyboard really does land in front of the eyes.
    //
    // The reverse does NOT hold and is not meant to: between 25 and 56.6 deg below the gaze the
    // summon rule relocates while this gate leaves the toggle alone, so pressing the toggle there
    // hides the keyboard rather than re-placing it. That is the right answer - 30 deg down is not
    // "behind you", and hiding is what pressing a toggle means. (UX P2-5.)
    if (w->visible && (id == "home" || id == "keyboard")) {
        const Vec3 toWin = Normalize(w->pose.position - m_head.position);
        if (Dot(toWin, m_head.Forward()) < 0.55f) {
            w->visible = false;
            ToggleWindow(id, true);
            return;
        }
    }
    ToggleWindow(id, !w->visible);
}

void App::ToggleWindow(const std::string& id, bool show) {
    Window* w = m_windows.Find(id);
    if (!w) return;
    if (show && !w->visible) {
        const Pose before = w->pose;
        // Re-open in front of the user if it's far behind them.
        const Vec3 toWin = Normalize(w->pose.position - m_head.position);
        // Transient panels always open directly in the user's current view
        // so summoning them while reclining or lying down always puts them in front of the eyes.
        const bool transient = id == "home" || id == "keyboard" || id == "vr-overlay" ||
                               id == "notices" || id == "launch";
        const bool followsDock = w->pinnable && w->pinned;
        if ((transient && !followsDock) || !m_placed.count(id) || (!followsDock && Dot(toWin, m_head.Forward()) < 0.3f)) {
            if (id == "keyboard") {
                PlaceOrRestoreKeyboard(w);
            }
            else if (id == "stats")
                w->pose = WindowManager::PlaceInFront(m_head, kStatsDistM, kStatsYawDeg, kStatsHeightM, 0);
            else if (id == "notices")
                w->pose = WindowManager::PlaceInFront(m_head, kNoticesDistM, 0, kNoticesHeightM, 0);  // above the main panel, not over it
            else if (id == "launch")
                w->pose = WindowManager::PlaceInFront(m_head, kLaunchDistM, 0, kLaunchHeightM, 0);
            else if (id == "vr-overlay")
                w->pose = WindowManager::PlaceInFront(m_head, kOverlayDistM, 0, kOverlayHeightM, 0);
            else if (id == "home") {
                w->pose = ComputeHomePose(m_windows, m_head);
            }
            else {
                float menuDist = kHomeDistM;
                float menuHeight = kHomeHeightNoMonM;
                const float nearestMonitorFront = NearestVisibleMonitorFront(m_windows, m_head);
                if (nearestMonitorFront < 9.f) {
                    menuDist = PanelDistanceInFrontOfMonitor(menuDist, nearestMonitorFront, 0.25f);
                    menuHeight = kHomeHeightWithMonM;
                }
                const float yawDeg = ChoosePanelYawDeg(m_windows, m_head, *w, menuDist);
                w->pose = WindowManager::PlaceInFront(m_head, menuDist, yawDeg, menuHeight, 0);
            }
            m_placed.insert(id);
            w->appear = 1;
            m_windows.FollowAnchorMove(*w, before);
        }
    }
    const bool wasVisible = w->visible;
    w->visible = show;
    if (show && !wasVisible) w->needsRedraw = true;
    if (id == "keyboard" && wasVisible && !show) SaveKeyboardPose();
    // In VR the controllers go to RinCast instead of the game while it's open, however it closes.
    if (id == "vr-overlay") {
        m_vrOverlay = show && m_mode == Mode::Vr;
        if (wasVisible && !show) screens::OnOverlayClosed(*this);
    }
}

void App::ShowMonitors(bool show) {
    m_monitorsVisible = show;
    for (auto& [id, ds] : m_desktopStreams)
        if (Window* w = m_windows.Find("monitor-" + std::to_string(id))) {
            w->visible = show && m_mode == Mode::Desktop;
            w->appear = w->visible ? 1.f : 0.f;
        }
}

// ---------------------------------------------------------------------------
// Modes
// ---------------------------------------------------------------------------

void App::SetDecoderWatchdogSuspended(bool suspended) {
    std::lock_guard lock(m_decoderMutex);
    for (const auto& [id, dec] : m_decoders) {
        if (dec) dec->SetWatchdogSuspended(suspended);
    }
}

void App::EnterMode(Mode m) {
    if (m == m_mode) return;
    RC_LOGI("Mode %d -> %d (vrState=%s hasFrame=%d noPic=%.1fs modeTime=%.1fs)", int(m_mode), int(m),
            m_vrState.c_str(), int(m_vrHasFrame), m_vrNoPicture, m_modeTime);
    const Mode prev = m_mode;
    m_mode = m;
    m_modeTime = 0;
    // A menu long-press that fired (or was still being held) in the previous mode must not carry
    // over: the leftover 0.6 s hold time / fired edge would otherwise misfire ToggleMenu or the
    // quick bar the moment a new mode (Home/Connecting) reads its input. Reset both hands' menu
    // state machine on the transition; the per-frame branches below still own the literals.
    for (auto& h : m_handState) { h.menu = false; h.menuHeld = 0; h.menuLongFired = false; }
    switch (m) {
        case Mode::Home:
            m_vrOverlay = false;
            ToggleWindow("vr-overlay", false);
            for (auto& w : m_windows.All()) w->visible = false;
            ToggleWindow("home", true);
            m_warp = 0;
            m_arrival = 0;
            break;
        case Mode::Connecting:
            ToggleWindow("home", true);
            break;
        case Mode::Desktop:
            SetDecoderWatchdogSuspended(true);
            ToggleWindow("home", false);
            ToggleWindow("launch", false);
            ToggleWindow("vr-overlay", false);
            if (m_settings.showStats) {
                // Re-anchor stats in front of the user when returning from VR/LaunchingVr so a head turn
                // during the game doesn't leave the panel behind the user on Desktop.
                if (prev == Mode::Vr || prev == Mode::LaunchingVr) {
                    if (Window* sw = m_windows.Find("stats")) sw->visible = false;
                }
                ToggleWindow("stats", true);
            }
            m_arrival = 0;
            m_vrIdleTracker.Reset();
            if (prev == Mode::Vr || prev == Mode::LaunchingVr) {
                {
                    std::lock_guard lock(m_decoderMutex);
                    uint32_t desktopSkipped = 0;
                    for (const auto& [id, dec] : m_decoders)
                        if (dec && id != rc::kVrStreamId) desktopSkipped += dec->SkippedFrames();
                    m_statsSkippedPrev = desktopSkipped;
                }
                m_client.SendControl({{"type", rc::msg::kStartDesktop}});
            }
            ShowMonitors(m_monitorsVisible);
            // R10: the desktop's own one-time hint. Both gestures it names are ones a reclined
            // user needs and neither is discoverable from the desktop itself: holding the right
            // stick to recenter is on the Help page's ninth line, and the quick bar's entrance - a
            // 0.6 s hold of the LEFT menu button (App::UpdateInput's `m_handState[h].menuHeld >=
            // 0.6f`, hand 0 only) - is a gesture with nothing on screen to suggest it.
            // Counted apart from vrMenuHints, which is the VR-mode one posted from case Mode::Vr
            // below and already capped at three there. Once is enough - the counter is persisted,
            // so this does not repeat on every connection or every headset start.
            if (m_settings.desktopHints < 1) {
                m_settings.desktopHints++;
                SaveSettings();
                PostNotice(Tr("notice.desktopHint"), "info");
            }
            break;
        case Mode::LaunchingVr:
            // A previous SteamVR error must not bounce the retry back to Desktop on the next frame.
            if (m_vrState == "error") m_vrState = "launching";
            // Going back to VR is the user's own doing (deck, Games list, SteamVR): whatever
            // they left before is no longer a reason to stay on the desktop.
            m_vrLeftByUser = false;
            m_vrOverlay = false;
            // Close the overlay through its own path so pending slider saves flush and the
            // two-press disconnect timer clears before everything else floats away.
            ToggleWindow("vr-overlay", false);
            // Everything floats away; hyperspace takes over.
            for (auto& w : m_windows.All())
                if (w->id != "notices") w->visible = false;
            m_tunnelOrientation = Quat::Yaw(std::atan2(-m_head.Forward().x, -m_head.Forward().z));
            m_warpSpeed = 0.15f;
            m_arrival = 0;
            // Wait for a new picture, not the one from when VR was left.
            m_vrHasFrame = false;
            m_vrLatched = false;
            m_vrFrameIndex = 0;
            m_vrLatchNs = 0;
            m_vrLatchedDisplayNs = 0;
            m_motionMoves = false;
            m_motionConsistent = false;
            m_motionFrameNs = 0;
            m_motionIntervalSmoothNs = 0;
            m_linkPolicy = {};
            m_linkPolicyTicks = 0;
            m_genQuota = {};
            m_genQuotaAnnounced = false;
            m_vrIdleTracker.Reset();
            m_vrMeta = {};
            m_scene.ClearExternal();
            m_scene.ClearKept();
            m_vrNoPicture = 0;
            // The desktop isn't shown in VR: stop its streams and free their decoders before the
            // VR decoder starts. A Quest 2 doesn't have the decoding hardware for both at once, and
            // the bandwidth is the game's. Leaving VR starts the desktop again.
            m_client.SendControl({{"type", rc::msg::kStopDesktop}});
            {
                std::vector<std::shared_ptr<VideoDecoder>> oldDecoders;
                {
                    std::lock_guard lock(m_decoderMutex);
                    for (const auto& [id, d] : m_desktopStreams) {
                        auto it = m_decoders.find(id);
                        if (it != m_decoders.end()) {
                            oldDecoders.push_back(std::move(it->second));
                            m_decoders.erase(it);
                        }
                    }
                    auto vrIt = m_decoders.find(rc::kVrStreamId);
                    m_statsSkippedPrev =
                        (vrIt != m_decoders.end() && vrIt->second) ? vrIt->second->SkippedFrames() : 0;
                }
            }
            m_client.SendControl({{"type", rc::msg::kStartVr}});
            ToggleWindow("launch", true);
            break;
        case Mode::Vr:
            SetDecoderWatchdogSuspended(false);
            m_vrOverlay = false;
            m_vrIdleTracker.Reset();
            for (auto& w : m_windows.All()) w->visible = false;
            if (m_settings.showStats) ToggleWindow("stats", true);
            // Free bandwidth for the game.
            m_client.SendControl({{"type", rc::msg::kStopDesktop}});
            if (m_settings.vrMenuHints < 3) {
                m_settings.vrMenuHints++;
                SaveSettings();
                PostNotice(Tr("notice.menuHint"), "info");
            }
            break;
    }
}

// Developer hooks for testing without controllers (e.g. in an emulator):
//   adb shell setprop debug.rincast.ui home,keyboard       windows to show (others are hidden)
//   adb shell setprop debug.rincast.tab 2                  page of the main panel
//   adb shell setprop debug.rincast.pc 10.0.2.2            extra PC address to probe
// And for measuring a VR stream's timing against the headset's log ("VR frame timing", "VR
// frame arrival"), changed while it runs:
//   adb shell setprop debug.rincast.prelatch_ms 1          that much extra work before the game's
//                                                          picture is picked up (0 to 5 ms): does
//                                                          the headset wake the app earlier for it?
//   adb shell setprop debug.rincast.slip 1                 ask the PC to let waiting pictures run
//                                                          out (SteamVR games); off by default, as
//                                                          a picture waiting measured faster
//   adb shell setprop debug.rincast.nowait 1                with slip, try no waiting picture even
//                                                          when the arrival margin exceeds 0.75 frame
//   adb shell setprop debug.rincast.pose_hold 0            send poses as soon as they are located,
//                                                          not held back for SteamVR's pickup
// On Linux the same come from the environment: DEBUG_RINCAST_PC, DEBUG_RINCAST_TAB, DEBUG_RINCAST_UI,
// DEBUG_RINCAST_PRELATCH_MS, DEBUG_RINCAST_SLIP, DEBUG_RINCAST_NOWAIT, DEBUG_RINCAST_POSE_HOLD.
static void DebugProperty(const char* name, char (&value)[92]) {
#ifdef __ANDROID__
    __system_property_get(name, value);
#else
    std::string env = name;
    for (char& c : env) c = c == '.' ? '_' : char(std::toupper(static_cast<unsigned char>(c)));
    const char* v = std::getenv(env.c_str());
    std::snprintf(value, sizeof(value), "%s", v ? v : "");
#endif
}

void App::PollDebugProperties() {
    if (m_time - m_lastDebugPoll < 1.f) return;
    m_lastDebugPoll = m_time;
    char value[92] = {};  // PROP_VALUE_MAX
    DebugProperty("debug.rincast.pc", value);
    if (value[0] && m_debugPc != value) {
        m_debugPc = value;
        rc::NetAddress a;
        if (rc::NetAddress::Parse(m_debugPc, rc::kDiscoveryPort, a)) m_discovery.AddProbeTarget(a);
    }
    value[0] = 0;
    DebugProperty("debug.rincast.tab", value);
    if (value[0] && m_debugTab != value) {
        m_debugTab = value;
        screens::SetPage(std::atoi(value));
    }
    value[0] = 0;
    DebugProperty("debug.rincast.ui", value);
    if (value[0] && m_debugUi != value) {
        m_debugUi = value;
        const std::string list = "," + m_debugUi + ",";
        for (const char* id : {"home", "keyboard", "stats", "vr-overlay"})
            ToggleWindow(id, list.find(std::string(",") + id + ",") != std::string::npos);
        RC_LOGI("debug.rincast.ui = %s", m_debugUi.c_str());
    }
    value[0] = 0;
    DebugProperty("debug.rincast.prelatch_ms", value);
    if (const float ms = std::clamp(float(std::atof(value)), 0.f, 5.f); ms != m_debugPreLatchMs) {
        m_debugPreLatchMs = ms;
        RC_LOGI("debug.rincast.prelatch_ms = %.1f: that much extra work before the game's picture is picked up", ms);
    }
    value[0] = 0;
    DebugProperty("debug.rincast.slip", value);
    if (const bool slip = value[0] == '1'; slip != m_debugSlip) {
        m_debugSlip = slip;
        RC_LOGI("debug.rincast.slip = %d: the PC is %s to let waiting pictures run out", int(slip),
                slip ? "asked" : "never asked");
    }
    value[0] = 0;
    DebugProperty("debug.rincast.nowait", value);
    if (const bool nowait = value[0] == '1'; nowait != m_debugNoWait) {
        m_debugNoWait = nowait;
        RC_LOGI("debug.rincast.nowait = %d: %s", int(nowait),
                nowait ? "the no-waiting-picture experiment is armed; slip and SteamVR are still required"
                       : "the no-waiting-picture experiment is off");
    }
    value[0] = 0;
    DebugProperty("debug.rincast.pose_hold", value);
    if (const bool hold = value[0] != '0'; hold != m_debugPoseHold) {
        m_debugPoseHold = hold;
        m_poseHoldNs = 0;
        RC_LOGI("debug.rincast.pose_hold = %d: poses are %s", int(hold),
                hold ? "held back until just before SteamVR takes them" : "sent as soon as located");
    }
    value[0] = 0;
    DebugProperty("debug.rincast.vr_gpu_sync_mode", value);
    if (value[0]) {
        errno = 0;
        char* endptr = nullptr;
        const long parsed = std::strtol(value, &endptr, 10);
        int mode = 0;
        if (errno != 0 || endptr == value || *endptr != '\0' || parsed < 0 || parsed > 2) {
            if (m_lastInvalidVrGpuSyncMode != value) {
                m_lastInvalidVrGpuSyncMode = value;
                RC_LOGW("debug.rincast.vr_gpu_sync_mode invalid value '%s', falling back to 0", value);
            }
        } else {
            m_lastInvalidVrGpuSyncMode.clear();
            mode = int(parsed);
        }
        if (mode != m_vrGpuSyncMode) {
            m_vrGpuSyncMode = mode;
            static constexpr const char* kSyncModeNames[3] = {"wait_each", "poll_only", "single_tail_wait"};
            RC_LOGI("debug.rincast.vr_gpu_sync_mode = %d (%s)", m_vrGpuSyncMode, kSyncModeNames[m_vrGpuSyncMode]);
        }
    } else if (m_vrGpuSyncMode != 0) {
        m_lastInvalidVrGpuSyncMode.clear();
        m_vrGpuSyncMode = 0;
        RC_LOGI("debug.rincast.vr_gpu_sync_mode = 0 (wait_each)");
    } else {
        m_lastInvalidVrGpuSyncMode.clear();
    }
}

void App::UpdateMode(float dt) {
    m_modeTime += dt;
    m_discovery.SetSearching(m_mode == Mode::Home);
    PollDebugProperties();
    UpdateUsbNetwork();
    // Until a PC is connected, and not while it's being reconnected to after a drop: the
    // music would only start to stop again.
    m_music.Update(m_settings.music && (m_mode == Mode::Home || m_mode == Mode::Connecting) && m_xr.Visible() &&
                   !Reconnecting());
    const auto clientState = m_client.GetState();
    switch (m_mode) {
        case Mode::Home:
            ReconnectTick();
            break;
        case Mode::Connecting:
            if (clientState == StreamClient::State::Connected) {
                // Introduce ourselves, then show the desktop.
                json info = HelloJson(m_xr, *m_headset, m_input, StreamSettingsForPc(), g_haveFrame ? &g_lastFrame : nullptr);
                info["type"] = rc::msg::kClientInfo;
                info["ackPcRevisions"] = m_appliedPcRevisions;
                if (m_settingsUpdateRevision < UINT64_MAX - 1) ++m_settingsUpdateRevision;
                info["settingsUpdateRevision"] = m_settingsUpdateRevision;
                m_client.SendControl(info);
                Platform::SetStreamingLocks(true);
                ApplyAudioRuntimeFromSettings();
                // Straight into SteamVR when asked, but not on a reconnect: one that comes back
                // while a game runs goes back into it anyway (kVrState), and one that comes back
                // on the desktop stays there.
                const bool reconnecting = Reconnecting();
                const bool launchSteamVr = m_settings.autoLaunchSteamVr && !reconnecting;
                if (!launchSteamVr) m_client.SendControl({{"type", rc::msg::kStartDesktop}});
                m_problem.clear();
                m_retryUntil = 0;
                m_retryAttempt = 0;
                m_reconnectAutoConnecting = false;
                if (m_settings.uiSounds) Platform::PlaySound(Platform::Sound::Connected);
                if (launchSteamVr)
                    LaunchSteamVr();
                else
                    EnterMode(Mode::Desktop);
            } else if (clientState == StreamClient::State::Failed) {
                m_problem = m_client.StatusText();
                // Play the problem sound only if auto-reconnect is not about to retry again.
                if (m_settings.uiSounds && !rc::ReconnectWindowOpen(m_retryUntil, m_time))
                    Platform::PlaySound(Platform::Sound::Problem);
                m_reconnectAutoConnecting = false;
                m_client.Disconnect();
                EnterMode(Mode::Home);
            }
            break;
        case Mode::Desktop:
        case Mode::LaunchingVr:
        case Mode::Vr:
            if (clientState == StreamClient::State::Failed || clientState == StreamClient::State::Idle) {
                const std::string status = m_client.StatusText();
                DisconnectNow();
                // Anything but the PC ending it on purpose is worth another try.
                if (status != "The PC ended the session." && status != Tr("notice.pcEndedSession") && !status.empty() && m_haveLast) {
                    m_problem = status;
                    rc::ReconnectStartWindow(m_time, m_retryUntil, m_lastRetry, m_retryAttempt);
                    if (m_settings.uiSounds) Platform::PlaySound(Platform::Sound::Problem);
                } else {
                    PostNotice(status.empty() ? Tr("notice.disconnected") : status, "warning");
                }
                return;
            }
            break;
    }

    if (m_mode == Mode::Desktop || m_mode == Mode::LaunchingVr || m_mode == Mode::Vr) RecoverFailedDecoders();

    // Hyperspace choreography.
    if (m_mode == Mode::LaunchingVr) {
        m_warp = Damp(m_warp, 1.f, 3.5f, dt);
        m_warpSpeed = std::min(1.f, m_warpSpeed + dt * 0.45f);  // accelerate into the jump
        if (m_vrHasFrame && m_vrState != "error") {
            if (m_vrState != "running") {
                RC_LOGW("VR: entering Mode::Vr on decoded frame while vrState=%s", m_vrState.c_str());
            }
            EnterMode(Mode::Vr);
        }
        // The PC sends the game, but no picture comes out of the decoder: say so, instead of
        // blaming SteamVR when the wait runs out.
        if (m_vrState == "running" && !m_vrHasFrame) m_vrNoPicture += dt;
        std::shared_ptr<VideoDecoder> vrDecoder;
        {
            std::lock_guard lock(m_decoderMutex);
            if (auto it = m_decoders.find(rc::kVrStreamId); it != m_decoders.end()) vrDecoder = it->second;
        }
        if (m_mode == Mode::LaunchingVr && m_vrNoPicture > 0 && (m_vrNoPicture > 15.f || (m_vrNoPicture > 3.f && vrDecoder && vrDecoder->Failed()))) {
            RC_LOGW("VR: the PC has been sending for %.0f s, but no picture could be shown. Decoder: %s, started %d, "
                    "failed %d, %u frames decoded, %dx%d",
                    m_vrNoPicture, vrDecoder ? "present" : "missing", vrDecoder && vrDecoder->Started(),
                    vrDecoder && vrDecoder->Failed(), vrDecoder ? vrDecoder->DecodedFrames() : 0u, m_vrEyeWidth * 2,
                    m_vrEyeHeight);
            PostNotice(Tr("notice.cantShow"), "error", "vr.retry");
            EnterMode(Mode::Desktop);
        } else if (m_mode == Mode::LaunchingVr && (m_vrState == "error" || m_modeTime > 100.f)) {
            PostNotice(m_vrState == "error" ? Tr("notice.vrError") : Tr("notice.vrTimeout"), "error", "vr.retry");
            EnterMode(Mode::Desktop);
        }
    } else if (m_mode == Mode::Vr) {
        // Arrival: a final burst of speed, then fade into the stream.
        m_arrival = std::min(1.f, m_arrival + dt / 0.9f);
        m_warpSpeed = m_arrival < 0.35f ? 1.f + m_arrival * 8.f : Damp(m_warpSpeed, 0.f, 4.f, dt);
        m_warp = 1.f - SmoothStep(0.25f, 1.f, m_arrival);
        // The game closed: back to the desktop after a short grace period.
        const bool pictureLive = m_vrHasFrame && m_vrState != "error" && m_vrState != "idle";
        if (m_vrIdleTracker.Update(true, m_xr.Running(), m_vrState == "running" || pictureLive, m_modeTime, dt)) {
            ExitVr();
        }
    } else {
        m_warp = Damp(m_warp, 0.f, 6.f, dt);
        m_warpSpeed = Damp(m_warpSpeed, 0.f, 3.f, dt);
    }
    m_warpPhase += m_warpSpeed * dt;

    for (auto& n : m_notices) n.age += dt;
    while (!m_notices.empty() && m_notices.front().age > m_notices.front().life) m_notices.pop_front();
    if (m_notices.empty()) ToggleWindow("notices", false);
}

// ---------------------------------------------------------------------------
// Network
// ---------------------------------------------------------------------------

static std::string JsonString(const json& j, const char* key, const std::string& def = {}) {
    if (!j.is_object()) return def;
    const auto it = j.find(key);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : def;
}

static int JsonInt(const json& j, const char* key, int def = 0) {
    if (!j.is_object()) return def;
    const auto it = j.find(key);
    return (it != j.end() && it->is_number_integer()) ? it->get<int>() : def;
}

static int64_t JsonInt64(const json& j, const char* key, int64_t def = 0) {
    if (!j.is_object()) return def;
    const auto it = j.find(key);
    return (it != j.end() && it->is_number_integer()) ? it->get<int64_t>() : def;
}

static float JsonFloat(const json& j, const char* key, float def = 0.f) {
    if (!j.is_object()) return def;
    const auto it = j.find(key);
    return (it != j.end() && it->is_number()) ? it->get<float>() : def;
}

static double JsonDouble(const json& j, const char* key, double def = 0.0) {
    if (!j.is_object()) return def;
    const auto it = j.find(key);
    return (it != j.end() && it->is_number()) ? it->get<double>() : def;
}

static bool JsonBool(const json& j, const char* key, bool def = false) {
    if (!j.is_object()) return def;
    const auto it = j.find(key);
    return (it != j.end() && it->is_boolean()) ? it->get<bool>() : def;
}

static uint8_t JsonUint8(const json& j, const char* key, uint8_t def = 0) {
    if (!j.is_object()) return def;
    const auto it = j.find(key);
    if (it == j.end() || !it->is_number_integer()) return def;
    if (it->is_number_unsigned()) {
        const auto v = it->get<uint64_t>();
        return v <= 255u ? static_cast<uint8_t>(v) : def;
    }
    const auto v = it->get<int64_t>();
    return (v >= 0 && v <= 255) ? static_cast<uint8_t>(v) : def;
}

static bool JsonOptionalInt(const json& j, const char* key) {
    const auto it = j.find(key);
    return it == j.end() || it->is_number_integer();
}

static bool JsonOptionalNumber(const json& j, const char* key) {
    const auto it = j.find(key);
    return it == j.end() || it->is_number();
}

void App::ProcessNetwork() {
    std::vector<json> queue;
    {
        std::lock_guard lock(m_netMutex);
        queue.swap(m_controlQueue);
    }
    for (auto& m : queue) {
        try {
            HandleControl(m);
        } catch (const std::exception& e) {
            RC_LOGW("Ignoring malformed control message: %s", e.what());
        } catch (...) {
            RC_LOGW("Ignoring malformed control message: unknown exception");
        }
        if (m.is_object() && JsonString(m, "type") == "_cloudTarget") {
            for (const char* key : {"secret", "token"}) {
                if (auto it = m.find(key); it != m.end() && it->is_string()) {
                    if (auto* s = it->get_ptr<std::string*>(); s && !s->empty()) {
                        rc::crypto::Wipe(s->data(), s->size());
                        s->clear();
                    }
                }
            }
        }
    }
    // Drip the headset log to the PC while a session is up (rc::msg::kHmdLog).
    const int64_t now = rc::NowNs();
    if (m_hmdLogNextPumpNs != 0 && now >= m_hmdLogNextPumpNs &&
        m_client.GetState() == StreamClient::State::Connected) {
        m_hmdLogNextPumpNs = now + rc::MsToNs(5000);
        PumpHmdLog();
    }
}

// Drip-feeds the headset's logs to the PC: the previous run's file first (evidence
// from before this app session, including a crash), then the live file as it grows.
// Pumped from the frame loop every few seconds while a PC session is up.
void App::PumpHmdLog() {
    // PC log takeover ("log.control"): while recording is off, neither read nor send.
    // The read cursor (m_hmdLogFile/m_hmdLogOffset) stays exactly where it was, and
    // file_log stops growing the file over the same window, so when record returns
    // true the pump resumes at the old offset with no gap and nothing sent twice.
    // m_hmdLogPrevDone also stays untouched: a previous-run log not yet delivered
    // is still delivered after re-enabling.
    if (!m_logRecord.load(std::memory_order_relaxed)) return;
    if (!m_hmdLogPrevDone) {
        m_hmdLogPrevDone = true;  // one attempt; a missing previous log is a normal first run
        const std::string prevRun = "prev-" + rv::FileLogRunId();
        if (std::FILE* prev = std::fopen(rv::FileLogPrevPath().c_str(), "rb")) {
            std::fseek(prev, 0, SEEK_END);
            const long size = std::ftell(prev);
            if (size > 0) {
                constexpr long kMaxPrevBytes = 512 * 1024;
                const long skip = size > kMaxPrevBytes ? (size - kMaxPrevBytes) : 0;
                std::fseek(prev, skip, SEEK_SET);
                std::vector<char> buf(size_t(size - skip));
                const size_t n = std::fread(buf.data(), 1, buf.size(), prev);
                std::fclose(prev);
                size_t off = 0;
                if (skip > 0) {
                    // Skip any partial leading line/UTF-8 sequence after seeking into the tail.
                    while (off < n && buf[off] != '\n') ++off;
                    if (off < n) ++off;
                    char banner[96];
                    std::snprintf(banner, sizeof(banner),
                                  "[... truncated earlier %ld bytes of previous headset log ...]\n",
                                  skip + long(off));
                    m_client.SendControl(json{{"type", rc::msg::kHmdLog}, {"run", prevRun},
                                              {"off", 0}, {"text", std::string(banner)}});
                }
                const size_t startOff = off;
                while (off < n) {
                    size_t chunk = std::min(n - off, size_t(8192));
                    if (off + chunk < n)  // not the last piece: never cut a multibyte character
                        chunk = std::max(rc::HmdLogBoundary(buf.data() + off, chunk), size_t(1));
                    m_client.SendControl(json{{"type", rc::msg::kHmdLog}, {"run", prevRun},
                                              {"off", size_t(skip) + off}, {"text", rc::HmdLogText(buf.data() + off, chunk)}});
                    off += chunk;
                }
                m_client.SendControl(json{{"type", rc::msg::kHmdLog}, {"run", prevRun},
                                          {"off", size_t(skip) + off}, {"text", ""}, {"final", true}});
                if (skip > 0) RC_LOGW("Previous log was %ld bytes; sent the last %ld", size, long(n - startOff));
            } else {
                std::fclose(prev);
            }
        }
    }
    const auto drainLive = [this](int maxChunks) -> bool {
        if (!m_hmdLogFile) return false;
        std::clearerr(m_hmdLogFile);
        char buf[8192];
        size_t n;
        int chunks = 0;
        bool more = false;
        while ((n = std::fread(buf, 1, sizeof(buf), m_hmdLogFile)) > 0) {
            const bool atEof = n < sizeof(buf);
            // Not at EOF: stop on a character boundary and seek the carried bytes back
            // for the next pump, so a split multibyte character never becomes "??".
            const size_t take = atEof ? n : std::max(rc::HmdLogBoundary(buf, n), size_t(1));
            m_client.SendControl(json{{"type", rc::msg::kHmdLog}, {"run", rv::FileLogRunId()},
                                      {"off", m_hmdLogOffset}, {"text", rc::HmdLogText(buf, take)}});
            m_hmdLogOffset += take;
            if (take < n) {
                std::fseek(m_hmdLogFile, -long(n - take), SEEK_CUR);
                more = true;
                break;
            }
            if (++chunks >= maxChunks && !atEof) {
                more = true;
                break;
            }
        }
        std::clearerr(m_hmdLogFile);
        return more;
    };
    const uint32_t curGen = rv::FileLogGeneration();
    if (m_hmdLogFile && curGen != m_hmdLogGen) {
        // LOG-2 (r32): drain the rotated tail in bounded 8-chunk slices per VR frame instead
        // of bursting multiple MiB in one tick. Keep the handle on the old file until EOF so
        // nothing is discarded across generation switches.
        if (drainLive(8)) {
            m_hmdLogNextPumpNs = rc::NowNs() + rc::MsToNs(50);
            return;  // finish the old file next pump before switching generation
        }
        std::fclose(m_hmdLogFile);
        m_hmdLogFile = nullptr;
        m_hmdLogOffset = 0;
    }
    if (!m_hmdLogFile) {
        const std::string path = rv::FileLogPath();
        if (path.empty()) return;
        if (curGen != m_hmdLogGen) m_hmdLogOffset = 0;  // rotated while we had no handle open
        m_hmdLogFile = std::fopen(path.c_str(), "rb");
        if (!m_hmdLogFile) return;
        m_hmdLogGen = curGen;
        if (m_hmdLogOffset > 0) std::fseek(m_hmdLogFile, long(m_hmdLogOffset), SEEK_SET);
    }
    if (drainLive(4)) m_hmdLogNextPumpNs = rc::NowNs() + rc::MsToNs(250);
}

void App::StopHmdLogPump() {
    if (m_hmdLogFile) std::fclose(m_hmdLogFile);
    m_hmdLogFile = nullptr;
    m_hmdLogNextPumpNs = 0;
}

static bool DecodeImage(const std::string& b64, Texture& out) {
    static const std::string chars = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    std::vector<uint8_t> bytes;
    uint32_t buf = 0;
    int bits = 0;
    for (char c : b64) {
        const size_t p = chars.find(c);
        if (p == std::string::npos) continue;
        buf = (buf << 6) | uint32_t(p);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            bytes.push_back(uint8_t(buf >> bits));
        }
    }
    return !bytes.empty() && LoadImageTexture(bytes, 4, true, true, out);
}

void App::HandleControl(const json& m) {
    if (!m.is_object()) return;
    const std::string type = JsonString(m, "type");
    if (type == "_cloudTokens") {
        m_settings.cloudRefreshToken = JsonString(m, "refresh");
        m_settings.cloudUserName = JsonString(m, "name");
        SaveSettings();
    } else if (type == "_connectFailed") {
        if (!m.contains("generation") || !m["generation"].is_number_unsigned() ||
            m["generation"].get<uint64_t>() != m_cloudConnectionGeneration)
            return;
        m_problem = JsonString(m, "error", Tr("computers.couldntConnect"));
        std::string safeErr = m_problem;
        if (const size_t qPos = safeErr.find('?'); qPos != std::string::npos) safeErr.erase(qPos);
        RC_LOGW("Connect failed (path=Cloud): %s", safeErr.c_str());
        EnterMode(Mode::Home);
    } else if (type == "_cloudTarget") {
        if (!m.contains("generation") || !m["generation"].is_number_unsigned() ||
            m["generation"].get<uint64_t>() != m_cloudConnectionGeneration)
            return;
        ConnectTarget t;
        t.name = JsonString(m, "name");
        t.cloudSession = JsonString(m, "session");
        t.connectSecret = JsonString(m, "secret");
        t.sessionToken = JsonString(m, "token");
        auto endpoints = [](const json& list, std::vector<rc::NetAddress>& out) {
            for (const auto& e : list) {
                rc::NetAddress a;
                if (e.is_string() && rc::NetAddress::ParseEndpoint(e.get<std::string>(), a)) out.push_back(a);
            }
        };
        if (const auto it = m.find("rendezvous"); it != m.end() && it->is_array()) endpoints(*it, t.rendezvous);
        if (const auto it = m.find("locals"); it != m.end() && it->is_array()) endpoints(*it, t.pcLocalAddrs);
        auto wipeLocalTarget = [&t] {
            if (!t.connectSecret.empty()) {
                rc::crypto::Wipe(t.connectSecret.data(), t.connectSecret.size());
                t.connectSecret.clear();
            }
            if (!t.sessionToken.empty()) {
                rc::crypto::Wipe(t.sessionToken.data(), t.sessionToken.size());
                t.sessionToken.clear();
            }
        };
        ScopeGuard localTargetGuard{wipeLocalTarget};
        if (!PrepareSettingsSyncForPc(JsonString(m, "serverId"))) {
            wipeLocalTarget();
            RC_LOGW("Cloud target rejected: settings sync preparation failed");
            m_problem = Tr("computers.couldntConnect");
            EnterMode(Mode::Home);
            return;
        }
        m_client.Connect(t, HelloJson(m_xr, *m_headset, m_input, StreamSettingsForPc(), g_haveFrame ? &g_lastFrame : nullptr));
        wipeLocalTarget();
    } else if (type == "_haptic") {
        const float freq = JsonFloat(m, "frequency", 0.f);
        m_input.Vibrate(JsonInt(m, "hand", 0), JsonFloat(m, "amplitude", 0.f),
                        std::max(0.02f, JsonFloat(m, "duration", 0.05f)),
                        freq > 0 ? freq : XR_FREQUENCY_UNSPECIFIED);
    } else if (type == rc::msg::kServerInfo) {
        if (!ApplyServerInfo(m)) return;
    } else if (type == rc::msg::kMonitors) {
        m_monitors.clear();
        if (const auto it = m.find("monitors"); it != m.end() && it->is_array()) {
            for (const auto& mon : *it) {
                if (!mon.is_object()) continue;
                m_monitors.push_back({JsonString(mon, "id"), JsonString(mon, "name"), JsonInt(mon, "index", 0),
                                      JsonInt(mon, "width", 0), JsonInt(mon, "height", 0), JsonBool(mon, "primary", false)});
            }
        }
    } else if (type == rc::msg::kStreamConfig) {
        const auto streamsIt = m.find("streams");
        const json emptyArr = json::array();
        const json& streams = (streamsIt != m.end() && streamsIt->is_array()) ? *streamsIt : emptyArr;
        if (JsonString(m, "kind") == "desktop") {
            if (m_mode == Mode::LaunchingVr || m_mode == Mode::Vr) {
                RC_LOGI("Ignoring desktop stream config while in VR mode (%d)", int(m_mode));
            } else {
                ConfigureDesktopStreams(streams);
            }
        } else if (!streams.empty() && streams[0].is_object())
            ConfigureVrStream(streams[0]);
    } else if (type == rc::msg::kVrState) {
        const std::string prevVrState = m_vrState;
        const bool wasActive = m_vrState == "launching" || m_vrState == "running";
        m_vrState = JsonString(m, "state", "idle");
        m_vrProducer = JsonString(m, "producer");
        m_vrApp = JsonString(m, "app");
        if (m_vrState != prevVrState) {
            RC_LOGI("VR state sync: %s -> %s (producer=%s, mode=%d, hasFrame=%d)", prevVrState.c_str(),
                    m_vrState.c_str(), m_vrProducer.c_str(), int(m_mode), int(m_vrHasFrame));
        }
        if (m.contains("error")) {
            std::string err = JsonString(m, "error");
            if (m.contains("errorKey")) {
                const std::string ek = JsonString(m, "errorKey");
                const char* tr = Tr(ek.c_str());
                if (tr != ek) err = tr;
            } else if (err == "SteamVR did not start. Check SteamVR on your PC.") {
                err = Tr("notice.steamVrDidNotStart");
            } else if (err == "SteamVR is not installed on this PC.") {
                err = Tr("notice.steamVrNotInstalled");
            } else if (err == "SteamVR display setup failed.") {
                err = Tr("notice.vrError");
            }
            PostNotice(err, "error");
        }
        const bool vrActive = m_vrState == "launching" || m_vrState == "running";
        // A VR app started from the PC: jump in. Only one that starts after VR has been
        // inactive for a while is new; the PC restarts the VR stream whenever a video setting
        // changes (every step of a slider) or SteamVR's resolution moves, and that reports
        // "waiting" and then "running" again within a second or two. Taking those for a new
        // game pulled the user out of the settings and into VR on every change.
        constexpr float kNewVrAppAfter = 10.f;
        const bool newVrApp = vrActive && !wasActive && m_time - m_vrLastActive > kNewVrAppAfter;
        if (vrActive || wasActive) m_vrLastActive = m_time;
        // A new one also ends a deliberate leave: that app is gone.
        if (newVrApp) m_vrLeftByUser = false;
        // Never while one the user deliberately left is still running there.
        if (newVrApp && !m_vrLeftByUser && m_mode == Mode::Desktop) EnterMode(Mode::LaunchingVr);
    } else if (type == rc::msg::kGames) {
        m_gamesAnswered = true;
        std::vector<GameInfo> games;
        if (const auto it = m.find("games"); it != m.end() && it->is_array()) {
            for (const auto& g : *it) {
                if (!g.is_object()) continue;
                GameInfo gi;
                gi.id = JsonString(g, "id");
                gi.name = JsonString(g, "name");
                gi.hasImage = JsonBool(g, "hasImage", false);
                for (auto& old : m_games)
                    if (old.id == gi.id && old.image.id) {
                        gi.image = old.image;
                        gi.imageRequested = true;
                        old.image = {};
                    }
                games.push_back(std::move(gi));
            }
        }
        for (auto& old : m_games) old.image.Destroy();
        m_games = std::move(games);
    } else if (type == "screenshot.saved") {
        m_shotSending = false;
        const bool ok = m.value("ok", false);
        const std::string saved = m.value("name", "");
        const int64_t bytes = m.value("size", int64_t(0));
        if (ok) RC_LOGI("Screenshot: the PC saved %s (%lld bytes)", saved.c_str(), (long long)bytes);
        else RC_LOGW("Screenshot: the PC couldn't save it");
    } else if (type == "games.image") {
        const std::string gameId = JsonString(m, "id");
        const std::string imgData = JsonString(m, "data");
        for (auto& g : m_games)
            if (g.id == gameId && !g.image.id) DecodeImage(imgData, g.image);
    } else if (type == rc::msg::kServerStats) {
        m_serverStats = m;
    } else if (type == rc::msg::kVrPoseWait) {
        OnPoseWait(m);
    } else if (type == rc::msg::kImeState) {
        m_keyboard.SetPcImeState(kb::ParseImeMode(JsonString(m, "mode")), JsonString(m, "lang"));
    } else if (type == rc::msg::kLogControl) {
        // The PC's log switch also governs this headset. record=false stops file
        // writes and the kHmdLog pump; level: 0=brief (Warn/Error), 1=standard
        // (Info+), 2=full (Debug+, the default until the first control arrives).
        //
        // Log audit P2-6: "the field is missing" and "the field is there but is not the type the
        // protocol says" are different situations and must not collapse into one answer, which is
        // what JsonBool/JsonInt did - both return their default for either case. Missing has to
        // mean the legacy default, because that is an old PC that never learned the key. Present
        // but wrong has to mean a malformed message, which must not silently become a value
        // nobody asked for: {"record":"no"} used to arrive as record=true and {"level":"full"} as
        // level=2, i.e. the two cases where ignoring the PC is loudest.
        //
        // Log audit round 3 P1-1: the DECISION those two paragraphs describe now lives in
        // rv::ResolveLogControl (app/log_policy.h), not inline here. This branch keeps only what
        // needs the json - which fields are present, whether each has the declared type, and the
        // value when it does - plus the atomic store, the file-log policy call and the two log
        // lines, all unchanged. What that buys is that the 18 message shapes can be asserted on
        // the host against the pure function instead of being re-derived by reading this branch.
        const bool hadRecord = m_logRecord.load(std::memory_order_relaxed);
        const auto recordIt = m.find("record");
        const auto levelIt = m.find("level");
        const bool hasRecord = recordIt != m.end();
        const bool recordIsBool = hasRecord && recordIt->is_boolean();
        const bool hasLevel = levelIt != m.end();
        const bool levelIsInt = hasLevel && levelIt->is_number_integer() && (levelIt->is_number_unsigned() ? (levelIt->get<uint64_t>() <= uint64_t(std::numeric_limits<int>::max())) : (levelIt->get<int64_t>() >= int64_t(std::numeric_limits<int>::min()) && levelIt->get<int64_t>() <= int64_t(std::numeric_limits<int>::max())));
        const rv::LogControlRequest req =
            rv::ResolveLogControl(hasRecord, recordIsBool, recordIsBool ? recordIt->get<bool>() : false,
                                  hadRecord, hasLevel, levelIsInt, levelIsInt ? levelIt->get<int>() : 0);
        const bool record = req.record;
        const int level = req.level;
        m_logRecord.store(record, std::memory_order_relaxed);
        rv::FileLogSetPolicy(record, level);
        RC_LOGI("Log control from PC: record=%d level=%d", record ? 1 : 0, level);
        if (req.recordMalformed || req.levelMalformed)
            RC_LOGW("Log control: malformed field ignored (record=%d level=%d), applied record=%d level=%d",
                    int(req.recordMalformed), int(req.levelMalformed), record ? 1 : 0, level);
    } else if (type == rc::msg::kNotice) {
        std::string text = JsonString(m, "text");
        const std::string action = JsonString(m, "action");
        if (m.contains("key")) {
            const std::string key = JsonString(m, "key");
            const char* tr = Tr(key.c_str());
            if (tr != key) text = tr;
        } else if (action == "vr.restartSteamVR" || text == "Restart SteamVR to use the new resolution.") {
            text = Tr("notice.restartSteamVR");
        } else if (text == "H.264 does not support this picture size; the stream switched to HEVC.") {
            text = Tr("notice.h264FallbackHevc");
        } else if (text == "SteamVR did not start. Check SteamVR on your PC.") {
            text = Tr("notice.steamVrDidNotStart");
        } else if (text == "SteamVR is not installed on this PC.") {
            text = Tr("notice.steamVrNotInstalled");
        } else if (text == "Launching game…") {
            text = Tr("notice.launchingGame");
        } else if (text == "Could not launch the game") {
            text = Tr("notice.couldNotLaunchGame");
        } else if (text == "This PC allowed the headset to connect.") {
            text = Tr("notice.pcAllowedConnect");
        } else if (text == "This PC now lets the headset use its mouse and keyboard.") {
            text = Tr("notice.inputAllowed");
        } else if (text == "This PC turned off the headset's mouse and keyboard. You can still watch." ||
                   text == "This PC has the headset's mouse and keyboard turned off. You can still watch.") {
            text = Tr("notice.inputDisabled");
        }
        PostNotice(text, JsonString(m, "level", "info"), action);
    }
}

void App::OnVideoFrame(rc::ReceivedFrame&& f) {
    bool wantKeyframe = false;
    {
        std::lock_guard lock(m_decoderMutex);
        auto it = m_decoders.find(f.streamId);
        if (it == m_decoders.end() || !it->second) return;
        if (it->second->Failed()) {
            m_refChainBroken[f.streamId] = true;
            return;
        }
        if (it->second->Codec() != f.codec) return;
        // A23 (queue bound) + A46 (TASK-RECOVERY-GUARD): judge the queue age at the decode
        // submission point (the Submit call below). A frame that queued longer than
        // rc::kQueueDropMs from its arrival (completeNs) to here is dropped: a momentary
        // freeze recovered by a keyframe beats half a second of queued latency.
        // A46: the recovery IDR is exempt - it is far larger than a P frame, so it queues
        // longer. Dropping it here threw away the very frame that rebuilds the chain,
        // which is why cap100 sessions never recovered (11-13%).
        const bool isKeyframe = (f.flags & rc::kVideoKeyframe) != 0;
        m_streamTenBit[f.streamId] = (f.flags & rc::kVideoHdr10) != 0;
        const int64_t nowNs = rc::NowNs();
        if (rc::FrameQueueExpired(nowNs, f.completeNs, isKeyframe)) {
            m_queueDrops++;
            m_queueDropStreak++;
            // Persistent PER-STREAM break state: a drop breaks the chain no matter how many
            // small P frames slip through the gate afterwards. The first break requests a
            // keyframe immediately - no longer gated on the streak reaching 5.
            const bool firstBreak = !m_refChainBroken[f.streamId];
            m_refChainBroken[f.streamId] = true;
            wantKeyframe = firstBreak || rc::QueueDropRequestKeyframe(m_queueDropStreak);
            if (nowNs - m_queueDropLogNs >= 5'000'000'000LL) {
                m_queueDropLogNs = nowNs;
                RC_LOGW("Decode queue overflow: %u frame(s) dropped after >%d ms queued so far "
                        "(keyframe first + every %u drops, streak %u)",
                        m_queueDrops, int(rc::kQueueDropMs), rc::kQueueDropKeyframeEvery, m_queueDropStreak);
            }
        } else {
            // A frame passed the gate: the request *cadence* starts over, but "broken" does not -
            // only a real keyframe reaching Submit clears that. The old code cleared here, so a
            // 1-4 frame drop streak interleaved with passing frames never asked for a keyframe.
            m_queueDropStreak = 0;
            const bool isRecovery = (f.flags & rc::kVideoRecovery) != 0;
            it->second->Submit(f.frameIndex, isKeyframe, isRecovery,
                               std::move(f.bitstream), std::move(f.metadata), f.completeNs);
            m_client.SetLastGoodFrame(f.streamId, it->second->LastGoodFrame());
            // While broken, actively re-request on every passing frame. NeedsKeyframe() is the
            // decoder's one-shot gap flag (kept as double insurance). A valid kVideoRecovery frame
            // that resumed the decoder also repairs the reference chain and clears m_refChainBroken.
            const bool decoderNeedsKeyframe = it->second->NeedsKeyframe();
            if (isKeyframe || (isRecovery && !decoderNeedsKeyframe)) m_refChainBroken[f.streamId] = false;
            wantKeyframe = m_refChainBroken[f.streamId] || decoderNeedsKeyframe;
        }
    }
    if (wantKeyframe) m_client.RequestKeyframe(f.streamId);
}

void App::RecoverFailedDecoders() {
    struct FailedDecoder {
        uint8_t id;
        std::shared_ptr<VideoDecoder> decoder;
        int streak;
    };
    std::vector<FailedDecoder> failed;
    const int64_t now = rc::NowNs();
    {
        std::lock_guard lock(m_decoderMutex);
        for (const auto& [id, decoder] : m_decoders) {
            if (!decoder || !decoder->Failed()) continue;
            auto& retryAt = m_decoderRetryNs[id];
            if (retryAt && now < retryAt) continue;
            retryAt = now + 5'000'000'000LL;
            const int streak = ++m_decoderFailStreak[id];
            failed.push_back({id, decoder, streak});
        }
    }
    for (const auto& entry : failed) {
        const uint8_t id = entry.id;
        const int streak = entry.streak;
        const int codecId = int(entry.decoder->Codec());
        bool triedNextTier = false;
        if (entry.decoder->Started() && entry.decoder->DecodedFrames() == 0) {
            const int selTier = entry.decoder->SelectedTier();
            if (selTier >= 0 && selTier < 2) {
                std::lock_guard lock(m_decoderMutex);
                int& floorTier = m_failedTierFloor[codecId];
                if (floorTier <= selTier) {
                    floorTier = selTier + 1;
                    triedNextTier = true;
                    RC_LOGW("Decoder stream %u produced 0 frames at tier %d on codec %d; retrying from tier %d before codec fallback",
                            id, selTier, codecId, floorTier);
                }
            }
        }
        bool switchedCodec = false;
        if (!triedNextTier && ((entry.decoder->Started() && entry.decoder->DecodedFrames() == 0) || streak >= 2)) {
            bool curTenBit = m_settings.tenBit;
            {
                std::lock_guard lock(m_decoderMutex);
                if (auto tbIt = m_streamTenBit.find(id); tbIt != m_streamTenBit.end()) curTenBit = tbIt->second;
            }
            const FallbackCodecTarget target = NextFallbackCodec(codecId, curTenBit);
            if (target.codec) {
                const bool targetChanged = (m_runtimeCodecFallback != target.codec) ||
                                           (m_runtimeTenBitFallback != int(target.tenBit));
                if (targetChanged) {
                    m_runtimeCodecFallback = target.codec;
                    m_runtimeTenBitFallback = int(target.tenBit);
                    switchedCodec = (m_client.GetState() == StreamClient::State::Connected);
                    RC_LOGW("Decoder stream %u failed on codec %d (%s, decoded=%u streak=%d); requesting PC fallback to %s %s",
                            id, codecId, curTenBit ? "10-bit" : "8-bit", entry.decoder->DecodedFrames(), streak,
                            target.codec, target.tenBit ? "10-bit" : "8-bit");
                    if (switchedCodec) {
                        const json fallbackUpdate = SettingsUpdateForPc();
                        m_client.SendControl(fallbackUpdate);
                    }
                }
            }
        }
        if (switchedCodec) continue;
        RC_LOGW("Decoder stream %u failed; rebuilding it and requesting a keyframe", id);
        auto replacement = std::make_unique<VideoDecoder>();
        {
            std::lock_guard lock(m_decoderMutex);
            if (auto tf = m_failedTierFloor.find(codecId); tf != m_failedTierFloor.end())
                replacement->SetMinTier(tf->second);
        }
        if (id == rc::kVrStreamId) {
            replacement->SetDecodeSampleSink([this](double ms) {
                m_decSamples.Push(float(ms));
                m_decSamples1s.Push(float(ms));
                m_client.FeedDecodeSample(ms);
            });
        }
        if (!replacement->Init(entry.decoder->Codec(), entry.decoder->Width(), entry.decoder->Height(), entry.decoder->Fps())) {
            RC_LOGE("Decoder stream %u recovery init failed; retrying in 5 s", id);
            continue;
        }
        std::shared_ptr<VideoDecoder> decoder = std::move(replacement);
        {
            std::lock_guard lock(m_decoderMutex);
            auto it = m_decoders.find(id);
            if (it == m_decoders.end() || it->second != entry.decoder) continue;
            m_decoders[id] = decoder;
            m_refChainBroken[id] = true;
        }
        m_client.ResetStream(id);
        m_client.RequestKeyframe(id);
        if (id == rc::kVrStreamId) {
            m_scene.ClearExternal();
            m_vrHasFrame = m_vrLatched = m_motionMoves = m_motionConsistent = false;
            m_scene.ClearKept();
            m_vrFrameIndex = 0;
            m_vrLatchNs = 0;
            m_vrLatchedDisplayNs = 0;
            if (m_mode != Mode::LaunchingVr) m_vrNoPicture = 0;
            m_motionFrameNs = 0;
            m_motionIntervalSmoothNs = 0;
            m_genQuota = {};
            m_vrIdleTracker.Reset();
            m_vrMeta = {};
            m_decSamples.Reset();
        } else {
            m_monitorFresh[id] = false;
            if (Window* w = m_windows.Find("monitor-" + std::to_string(id))) w->videoReady = false;
        }
        RC_LOGI("Decoder stream %u recovered; waiting for a keyframe", id);
    }
}

void App::ConfigureDesktopStreams(const json& streams) {
    std::map<uint8_t, DesktopStreamInfo> next;
    for (const auto& s : streams) {
        if (!s.is_object()) continue;
        DesktopStreamInfo d;
        d.streamId = JsonUint8(s, "streamId", uint8_t(1));
        d.monitorId = JsonString(s, "monitorId");
        d.name = JsonString(s, "name");
        d.width = std::max(1, JsonInt(s, "width", 1920));
        d.height = std::max(1, JsonInt(s, "height", 1080));
        d.codec = rc::VideoCodec(JsonInt(s, "codec", 1));
        d.fps = JsonFloat(s, "fps", 60.f);
        d.primary = JsonBool(s, "primary", false);
        if (!d.primary) {
            for (const auto& mon : m_monitors) {
                if (mon.id == d.monitorId) {
                    d.primary = mon.primary;
                    break;
                }
            }
        }
        next[d.streamId] = d;
    }
    // A new stream counts its frames from the start and can't continue the old one's picture,
    // so even with the same size the decoder and frame tracking have to start over too.
    for (auto& [id, d] : next) {
        auto dec = std::make_unique<VideoDecoder>();
        dec->Init(d.codec, d.width, d.height, d.fps);
        {
            std::shared_ptr<VideoDecoder> oldDec;
            {
                std::lock_guard lock(m_decoderMutex);
                auto& slot = m_decoders[id];
                oldDec = std::move(slot);
                slot = std::move(dec);
                m_decoderRetryNs.erase(id);
                m_decoderFailStreak.erase(id);
                m_refChainBroken.erase(id);
            }
        }
        m_client.ResetStream(id);
        if (m_monitorLayers.count(id)) {
            m_monitorFresh[id] = false;
            if (m_xr.DestroySwapchain(m_monitorLayers[id])) m_monitorLayers.erase(id);
        }
        Window* w = m_windows.Create("monitor-" + std::to_string(id), WindowKind::Video);
        w->title = d.name;
        w->aspect = float(d.height) / float(d.width);
        w->minWidthM = 0.4f;
        w->maxWidthM = 6.f;
        w->videoReady = false;
        // The white grab bar and corner marks were only there to resize the screen.
        // Grip the picture and push the stick sideways to change its size.
        w->showChrome = false;
    }
    for (auto& [id, d] : m_desktopStreams) {
        if (!next.count(id)) {
            m_windows.Remove("monitor-" + std::to_string(id));
            std::shared_ptr<VideoDecoder> oldDec;
            {
                std::lock_guard lock(m_decoderMutex);
                auto it = m_decoders.find(id);
                if (it != m_decoders.end()) {
                    oldDec = std::move(it->second);
                    m_decoders.erase(it);
                }
                m_refChainBroken.erase(id);
                m_decoderRetryNs.erase(id);
                m_decoderFailStreak.erase(id);
            }
            oldDec.reset();
            m_monitorFresh.erase(id);
            if (m_monitorLayers.count(id)) {
                if (m_xr.DestroySwapchain(m_monitorLayers[id])) m_monitorLayers.erase(id);
            }
            m_client.DropStream(id);
        }
    }
    std::map<uint8_t, MonitorLayoutDesc> prevLayout;
    for (const auto& [id, d] : m_desktopStreams) prevLayout[id] = {d.width, d.height};
    std::map<uint8_t, MonitorLayoutDesc> nextLayout;
    for (const auto& [id, d] : next) nextLayout[id] = {d.width, d.height};
    const bool relayout = ShouldRelayoutMonitors(m_monitorsLaidOut, prevLayout, nextLayout);
    m_desktopStreams = next;
    LayoutMonitors(relayout);
    m_monitorsLaidOut = true;
    ShowMonitors(m_monitorsVisible);
}

void App::ConfigureVrStream(const json& s) {
    if (!s.is_object()) return;
    const int eyeW = JsonInt(s, "eyeWidth", 0), eyeH = JsonInt(s, "eyeHeight", 0);
    if (eyeW <= 0 || eyeH <= 0) return;
    if (!JsonOptionalInt(s, "codec") || !JsonOptionalNumber(s, "fps")) {
        RC_LOGW("Ignoring malformed VR stream config");
        return;
    }
    const auto codec = rc::VideoCodec(JsonInt(s, "codec", 1));
    // Foveated: the frames come smaller, and are stretched back to eyeWidth x eyeHeight.
    int codedW = eyeW, codedH = eyeH;
    bool nextFoveated = false;
    VideoFoveation nextFoveation = {};
    int fovW = 0, fovH = 0;
    const auto fovIt = s.find("foveation");
    if (fovIt != s.end()) {
        if (!fovIt->is_object() ||
            !JsonOptionalInt(*fovIt, "eyeWidth") ||
            !JsonOptionalInt(*fovIt, "eyeHeight") ||
            !JsonOptionalNumber(*fovIt, "size")) {
            RC_LOGW("Ignoring malformed VR stream config");
            return;
        }
        const int fw = JsonInt(*fovIt, "eyeWidth", 0), fh = JsonInt(*fovIt, "eyeHeight", 0);
        const float size = JsonFloat(*fovIt, "size", 0.f);
        if (fw > 0 && fh > 0 && fw <= eyeW && fh <= eyeH && std::isfinite(size) && size > 0.05f && size < 0.99f &&
            float(fw) >= float(eyeW) * size && float(fh) >= float(eyeH) * size) {
            codedW = fw;
            codedH = fh;
            nextFoveated = true;
            nextFoveation.size = size;
            nextFoveation.density[0] = std::clamp((float(fw) / eyeW - size) / (1.f - size), 1e-3f, 1.f);
            nextFoveation.density[1] = std::clamp((float(fh) / eyeH - size) / (1.f - size), 1e-3f, 1.f);
            const float initX = rc::SnapFoveaOriginToEvenPixels((1.f - size) * 0.5f, size, nextFoveation.density[0], uint32_t(eyeW));
            const float initY = rc::SnapFoveaOriginToEvenPixels((1.f - size) * 0.5f, size, nextFoveation.density[1], uint32_t(eyeH));
            for (int eye = 0; eye < 2; eye++) {
                nextFoveation.start[eye][0] = initX;
                nextFoveation.start[eye][1] = initY;
            }
            fovW = fw;
            fovH = fh;
        }
    }
    // ROUND18 L2-FIX2: a plain (un-foveated) stream is also encoded below the render
    // size now. Prefer the PC's reported per-eye coded size so the decoder matches the
    // real frame; an old PC omits these keys, so fall back to the render size. Gated
    // on !nextFoveated so a valid foveation block above keeps sole ownership.
    if (!nextFoveated) {
        if (!JsonOptionalInt(s, "codedWidth") || !JsonOptionalInt(s, "codedHeight")) {
            RC_LOGW("Ignoring malformed VR stream config");
            return;
        }
        const int cw = JsonInt(s, "codedWidth", 0), ch = JsonInt(s, "codedHeight", 0);
        if (cw > 0 && ch > 0 && cw <= eyeW && ch <= eyeH) {
            codedW = cw;
            codedH = ch;
        }
    }
    const float fallbackFps = m_xr.RefreshRate() > 0 ? m_xr.RefreshRate() : 72.f;
    const float fps = JsonFloat(s, "fps", fallbackFps);
    m_vrEyeWidth = eyeW;
    m_vrEyeHeight = eyeH;
    m_vrCodedEyeWidth = codedW;
    m_vrCodedEyeHeight = codedH;
    m_vrCodec = codec;
    m_linkPolicy = {};      // VD-OBSERVE: a fresh stream starts judging from scratch
    m_linkPolicyTicks = 0;
    m_genQuota = {};
    m_genQuotaAnnounced = false;
    m_vrFoveated = nextFoveated;
    if (nextFoveated) {
        m_vrFoveation = nextFoveation;
        RC_LOGI("VR stream: foveated, %dx%d per eye shown at %dx%d", fovW, fovH, eyeW, eyeH);
    }
    auto dec = std::make_unique<VideoDecoder>();
    {
        std::lock_guard lock(m_decoderMutex);
        if (auto tf = m_failedTierFloor.find(int(codec)); tf != m_failedTierFloor.end())
            dec->SetMinTier(tf->second);
    }
    // R3: per-frame decode costs feed the diagnostics quantiles (set before Init starts the threads).
    // TASK-DEC-PERCENTILE-2026-11-20 §1.3: the same per-frame cost lands in the app's own
    // sampler, whose percentiles the diag line reads (the client's copy stays switch-gated).
    dec->SetDecodeSampleSink([this](double ms) {
        m_decSamples.Push(float(ms));
        m_decSamples1s.Push(float(ms));
        m_client.FeedDecodeSample(ms);
    });
    dec->Init(codec, codedW * 2, codedH, fps);  // ROUND18 L4 fallback
    {
        std::shared_ptr<VideoDecoder> oldDec;
        {
            std::lock_guard lock(m_decoderMutex);
            auto& slot = m_decoders[rc::kVrStreamId];
            oldDec = std::move(slot);
            slot = std::move(dec);
            m_decoderRetryNs.erase(rc::kVrStreamId);
            m_decoderFailStreak.erase(rc::kVrStreamId);
            m_refChainBroken.erase(rc::kVrStreamId);
        }
    }
    m_scene.ClearExternal();
    m_scene.ClearKept();
    m_client.ResetStream(rc::kVrStreamId);
    CreateVrSwapchain();
    m_vrHasFrame = false;
    m_vrLatched = false;
    m_vrFrameIndex = 0;
    m_vrLatchNs = 0;
    m_vrLatchedDisplayNs = 0;
    m_vrNoPicture = 0;
    m_vrIdleTracker.Reset();
    m_vrMeta = {};
    m_motionMoves = false;
    m_motionConsistent = false;
    m_motionFrameNs = 0;
    m_motionIntervalSmoothNs = 0;
    // A new stream starts with nothing waiting and nothing known about its timing.
    m_behindSinceNs = m_slipUntilNs = m_slipRetryNs = m_queueKeptUntilNs = m_queuePolicyLogNs = 0;
    m_slips.clear();
    m_arrivalSpread.clear();
    m_queueWanted = 1;
}

void App::CreateVrSwapchain() {
    // Upscaling only has a job while the stream is below the headset's own resolution.
    const float resolvedScale = rc::ResolveVrUpscale(m_settings.upscaling, m_xr.RecommendedWidth(), m_vrEyeWidth,
                                                    m_scene.UpscalerReady());
    if (m_vrSwapchain.handle && !m_xr.DestroySwapchain(m_vrSwapchain)) return;
    for (auto& sc : m_vrEyeSwapchains) {
        if (sc.handle && !m_xr.DestroySwapchain(sc)) return;
    }
    const float s = resolvedScale;
    int eyeW = std::max(2, (int(m_vrEyeWidth * s + 0.5f) + 1) & ~1);
    int eyeH = std::max(2, (int(m_vrEyeHeight * s + 0.5f) + 1) & ~1);
    int fullW = eyeW * 2;
    const uint32_t runtimeMaxW = m_xr.MaxSwapchainWidth();
    const uint32_t runtimeMaxH = m_xr.MaxSwapchainHeight();
    const uint32_t maxSingleW = runtimeMaxW > 0 ? std::min<uint32_t>(runtimeMaxW, 4096u) : 4096u;
    const uint32_t maxSingleH = runtimeMaxH > 0 ? std::min<uint32_t>(runtimeMaxH, 4096u) : 4096u;
#ifndef RINCAST_PICO_LEGACY
    const bool splitEyes = fullW > int(maxSingleW);
#else
    const bool splitEyes = false;
#endif
    m_vrSplitEyes = splitEyes;
    if (splitEyes) {
        float clampScale = 1.0f;
        if (eyeW > int(maxSingleW)) clampScale = std::min(clampScale, float(maxSingleW) / float(eyeW));
        if (eyeH > int(maxSingleH)) clampScale = std::min(clampScale, float(maxSingleH) / float(eyeH));
        if (clampScale < 1.0f) {
            eyeW = std::max(2, std::min(int(maxSingleW) & ~1, int(eyeW * clampScale + 0.5f) & ~1));
            eyeH = std::max(2, std::min(int(maxSingleH) & ~1, int(eyeH * clampScale + 0.5f) & ~1));
        }
        for (int eye = 0; eye < 2; eye++) {
            if (!m_xr.CreateSwapchain(eyeW, eyeH, GL_SRGB8_ALPHA8, 1, false, m_vrEyeSwapchains[eye], 1,
                                      eye == 0 ? "vr-left" : "vr-right")) {
                for (int prev = 0; prev < eye; prev++) m_xr.DestroySwapchain(m_vrEyeSwapchains[prev]);
                m_vrHasFrame = false;
                RC_LOGE("VR per-eye swapchain creation failed (%dx%d); a decoded frame will retry it", eyeW, eyeH);
                return;
            }
        }
        m_vrUpscaleSetting = m_settings.upscaling;
        m_vrUpscaled = resolvedScale > 1.f;
        RC_LOGI("VR swapchain: %u images, %dx%d per eye (split, limit %ux%u)", m_xr.SwapchainImages(), eyeW, eyeH,
                maxSingleW, maxSingleH);
        return;
    }
    if (fullW > int(maxSingleW) || eyeH > int(maxSingleH)) {
        // Clamp uniformly to fit single-swapchain limits (e.g. legacy PVR where splitEyes is off,
        // or tall eyes whose pair already fits maxSingleW).
        const int beforeW = eyeW, beforeH = eyeH;
        float clampScale = 1.0f;
        if (fullW > int(maxSingleW)) clampScale = std::min(clampScale, float(maxSingleW) / float(fullW));
        if (eyeH > int(maxSingleH)) clampScale = std::min(clampScale, float(maxSingleH) / float(eyeH));
        eyeW = std::max(2, std::min(int(maxSingleW / 2) & ~1, int(eyeW * clampScale + 0.5f) & ~1));
        eyeH = std::max(2, std::min(int(maxSingleH) & ~1, int(eyeH * clampScale + 0.5f) & ~1));
        fullW = eyeW * 2;
        RC_LOGW("VR swapchain: single image %dx%d per eye exceeds limit %ux%u; scaled to %dx%d",
                beforeW, beforeH, maxSingleW, maxSingleH, eyeW, eyeH);
    }
    if (!m_xr.CreateSwapchain(fullW, eyeH, GL_SRGB8_ALPHA8, 1, false, m_vrSwapchain, 1, "vr")) {
        m_vrHasFrame = false;
        RC_LOGE("VR swapchain creation failed; a decoded frame will retry it");
        return;
    }
    m_vrUpscaleSetting = m_settings.upscaling;
    m_vrUpscaled = resolvedScale > 1.f;
    // ROUND18 L8-TELEM: the queue depth the runtime gave the stream's swapchain; read it
    // against the submit->lit time in the diag line.
    RC_LOGI("VR swapchain: %u images, %dx%d", m_xr.SwapchainImages(), m_vrSwapchain.width, m_vrSwapchain.height);
}

// ---------------------------------------------------------------------------
// Layout
// ---------------------------------------------------------------------------

void App::LayoutHome(bool force) {
    Window* home = m_windows.Find("home");
    if (!home || (!force && home->appear >= 0.01f)) return;
    home->pose = ComputeHomePose(m_windows, m_head);
}

void App::LayoutMonitors(bool force) {
    if (!force || m_desktopStreams.empty()) return;
    // Arrange monitors on an arc around the user, primary in the middle.
    std::vector<uint8_t> order;
    for (auto& [id, d] : m_desktopStreams) order.push_back(id);
    const float distance = m_settings.screenDistance;
    const float width = m_settings.screenWidthM > 0.05f ? m_settings.screenWidthM : 1.24f * distance / 1.35f;
    const float gapM = 0.10f;
    const float monitorHeightOffset = m_settings.screenHeightM >= -0.8f ? m_settings.screenHeightM : 0.04f * distance;
    // A portrait monitor is a landscape one turned on its side: as tall as the others are
    // wide, not as wide (that made a 16:10 one 2.3 m tall).
    std::vector<float> widths(order.size(), width);
    for (size_t i = 0; i < order.size(); i++) {
        if (Window* w = m_windows.Find("monitor-" + std::to_string(order[i])); w && w->aspect > 1.f)
            widths[i] = width / w->aspect;
    }
    int primaryIndex = -1;
    for (size_t i = 0; i < order.size(); ++i) {
        if (m_desktopStreams[order[i]].primary) {
            primaryIndex = int(i);
            break;
        }
    }
    const std::vector<float> yaws = ComputeMonitorArcYawDeg(widths, distance, gapM, true, primaryIndex);
    // R7b: a screen the user placed themselves comes back exactly as they left it - its own pose,
    // width, curve and tilt - instead of into its arc slot. The arc above is still computed for
    // every screen and is still what a screen with no usable remembered entry gets, so a fresh
    // install, a settings.json from before the key and a monitor added mid-session all lay out
    // exactly as they did before. This does mean a relayout triggered by a resolution change now
    // RESTORES the arrangement rather than re-deriving it: the width stays the one the user chose
    // unless the new aspect would make the window taller than 3 m (P2-2 below), and the placement
    // is rebuilt relative to the head that is reconnecting rather than to the room it was saved
    // in. That is the point of remembering it; ShouldRelayoutMonitors' triggers are untouched,
    // they just no longer throw the user's placement away.
    size_t remembered = 0;
    for (size_t i = 0; i < order.size(); i++) {
        Window* w = m_windows.Find("monitor-" + std::to_string(order[i]));
        if (!w) continue;
        const rv::DesktopWindowLayout* saved =
            FindRememberedDesktopLayout(m_settings.desktopLayouts, int(order[i]));
        if (saved) {
            w->widthM = saved->widthM;
            // P2-2 (orientation flip): the width is the user's, and the height is width * aspect,
            // so a 1.53 m wide 16:10 save reconnected as a 1080x1920 stream comes back 2.72 m
            // TALL - taller than the arc branch would ever have made it, and tall enough to run
            // off the floor and the ceiling at once. Cap the height at 3 m by taking the width
            // back to suit the NEW aspect. The min() keeps the user's width whenever the aspect
            // did not change, so a plain reconnect restores exactly what was saved.
            if (saved->widthM * w->aspect > 3.0f) w->widthM = std::min(saved->widthM, 3.0f / w->aspect);
            w->curveRadius = saved->curveRadius;
            w->roll = saved->roll;
        } else {
            // UX r33: an arc slot always starts level - the old code left a dragged roll in place
            // here, which "reset layout" could then never clear (memory gone, tilt kept).
            const rv::DesktopWindowPoseState next = rv::ApplyDesktopArcSlot(
                {w->widthM, w->curveRadius, w->roll}, widths[i], m_settings.curvature, distance);
            w->widthM = next.widthM;
            w->curveRadius = next.curveRadius;
            w->roll = next.roll;
        }
#ifdef RINCAST_PICO_LEGACY
        w->layerBacked = false;
#else
        w->layerBacked = m_settings.sharpLayers && (w->curveRadius == 0 || m_xr.CylinderLayers());
#endif
        if (saved) {
            // UX P1-2 / P1-3: rebuilt through PlaceInFront from the head-relative triple, so the
            // restored screen lands in the SAME coordinate system as the arc slot the else branch
            // below gives a screen with no memory. The old code wrote a stored WORLD pose back
            // verbatim, which mixed the two: the review measured a restored screen 40.6 deg off
            // the gaze against the arc's 5.7 deg, behind the user once they turned around, and -
            // because LayoutMonitors never runs ResolveMonitorArcOverlap - a new screen handed an
            // arc slot computed as if the restored one were also on the arc, i.e. a slot that was
            // already occupied (the phantom arc position). FindRememberedDesktopLayout has already
            // checked this entry with DesktopWindowLayoutUsable and DesktopLayoutsFromJson has
            // already sanitized it, so the triple is inside the drag's own bounds.
            w->pose = WindowManager::PlaceInFront(m_head, saved->distM, saved->yawDeg, saved->heightOffM);
            ++remembered;
        } else {
            w->pose = WindowManager::PlaceInFront(m_head, distance, yaws[i], monitorHeightOffset);
        }
    }
    // UX P1-3 (round 3): the arc computed at the top of this function is for EVERY screen, and the
    // remembered ones then throw their slot away - so the slot a screen with no memory gets assumes
    // the remembered ones are standing in theirs. They are not, they are wherever the user put them,
    // and the phantom is a real occlusion: measured with the round-2 review's method (eye-point ray
    // against the screen plane, 61x61 samples per face) the mixed envelope hid up to 100% of a new
    // screen and left 38.0% of placements with more than a quarter of one hidden, where the all-arc
    // layout HEAD gives over the same envelope hides 0%. ResolveMonitorArcOverlap already separates
    // screens like this, but its only call site is the drag-end path in UpdateInput, whose gate is
    // `prevDragged`, so LayoutMonitors never tidied anything.
    //
    // The scope is exactly the MIXED set. All-remembered is the reconnect norm and all-arc is HEAD's
    // behaviour for a fresh install, a settings.json from before the key and a monitor added
    // mid-session; neither enters this block, so neither moves by one bit (22500 non-mixed placements
    // compared bit for bit, .patchwork/ux_fix3/occl.cpp).
    //
    // Inside it, only the screens this function just placed may move. A remembered screen is the
    // user's own arrangement - two of them may even overlap on purpose - so every remembered screen
    // is passed as locked to ResolveMonitorArcOverlap (and the write-back skips all of them too).
    // Passing the full locked mask lets newly placed screens solve directly against the real
    // positions of ALL remembered screens in one pass, avoiding the phantom-push residual that
    // occurred when a single anchor allowed the resolver to nudge a second remembered screen and
    // then discarded that move.
    if (remembered > 0 && remembered < order.size()) {
        // Measured in the frame the write-back places in, exactly as the drag-end path measures it:
        // PlaceInFront uses the head's own up when the head is steep or reclined and the world's
        // otherwise. Deriving the flag the way CaptureDesktopWindowLayouts derives it keeps the
        // measurement, the write-back and the capture that follows in one frame; both hysteresis
        // updates are idempotent for a single sample and PlaceInFront runs them again itself.
        const bool headFrame = rv::PlaceInHeadFrame(
            UpdateSteepHysteresis(std::fabs(m_head.Forward().y), SharedPlaceSteep()),
            rv::UpdateSharedPlaceReclined(rv::HeadUpDotWorldUp(m_head.orientation)));
        const Vec3 upAxis = headFrame ? m_head.Up() : Vec3{0, 1, 0};
        Vec3 layFwd = m_head.Forward();
        if (!headFrame) layFwd.y = 0;
        layFwd = layFwd - upAxis * Dot(layFwd, upAxis);
        layFwd = Length(layFwd) > 1e-4f ? Normalize(layFwd) : Vec3{0, 0, -1};
        const Vec3 rightAxis = Normalize(Cross(layFwd, upAxis));
        size_t movedScreens = 0;
        struct PlacedMon {
            Window* w;
            float yawDeg;
            float dist;
            float heightOff;
            bool fromMemory;
        };
        std::vector<PlacedMon> mons;
        size_t lockedMons = 0;
        for (size_t i = 0; i < order.size(); i++) {
            Window* w = m_windows.Find("monitor-" + std::to_string(order[i]));
            if (!w) continue;
            const Vec3 delta = w->pose.position - m_head.position;
            const float heightOff = Dot(delta, upAxis);
            const Vec3 horiz = delta - upAxis * heightOff;
            const float dist = std::max(0.35f, Length(horiz));
            const float yawRad = std::atan2(Dot(horiz, rightAxis), Dot(horiz, layFwd));
            const bool fromMemory =
                FindRememberedDesktopLayout(m_settings.desktopLayouts, int(order[i])) != nullptr;
            if (fromMemory) ++lockedMons;
            mons.push_back({w, yawRad * 180.f / kPi, dist, heightOff, fromMemory});
        }
        if (mons.size() >= 2 && lockedMons > 0 && lockedMons < mons.size()) {
            int anchorIdx = -1;
            for (size_t i = 0; i < mons.size(); ++i)
                if (mons[i].fromMemory) {
                    anchorIdx = int(i);
                    break;
                }
            std::vector<float> layYaws, layWidths, layDists, layHeights, layYCenters;
            std::vector<bool> layLocked;
            for (const auto& e : mons) {
                layYaws.push_back(e.yawDeg);
                layWidths.push_back(e.w->widthM);
                layDists.push_back(e.dist);
                // Height and centre divided by that screen's own distance, so the resolver's
                // vertical test compares ANGLES rather than metres. The drag-end path can pass
                // metres because it separates neighbours the user is dragging among at broadly one
                // distance; here a remembered screen may sit anywhere in [0.35, 15] m beside an arc
                // screen at settings.screenDistance, and in metres a 0.6 m screen 4.1 m away and
                // 1.0 m up reads as "vertically clear of" a 1.53 m screen at 1.51 m while sitting
                // square behind it (measured: 100% hidden; metric heights leave 3.1% of the mixed
                // envelope above 25% where normalized ones leave 0.1%, and that 0.1% is exactly the
                // set HEAD's own all-arc layout also exceeds 25% on at the same width and distance).
                // Dividing both sides by the same distance turns the test into the same interval
                // overlap in radians, 0.04 rad = 2.3 deg of slack, so a real vertical stack - the
                // user's, and the reason heights and yCenters are passed at all - stays a stack.
                layHeights.push_back(e.w->HeightM() / e.dist);
                layYCenters.push_back(e.heightOff / e.dist);
                layLocked.push_back(e.fromMemory);
            }
            // Identity unless an unlocked screen overlaps a locked or another unlocked screen, so
            // an arrangement that already fits and a deliberate stack or mem-mem overlap come back
            // untouched and nothing below runs.
            if (ResolveMonitorArcOverlap(layYaws, layWidths, layDists, 0.10f, anchorIdx, layHeights,
                                         layYCenters, true, layLocked)) {
                for (size_t i = 0; i < mons.size(); ++i) {
                    if (mons[i].fromMemory) continue;
                    if (std::fabs(layYaws[i] - mons[i].yawDeg) <= 0.05f) continue;
                    // PlaceInFront writes the pose and nothing else, so the width, the curve and the
                    // roll the loop above gave this window are still the ones it keeps.
                    mons[i].w->pose =
                        WindowManager::PlaceInFront(m_head, mons[i].dist, layYaws[i], mons[i].heightOff);
                    ++movedScreens;
                }
            }
        }
        if (movedScreens > 0) {
            RC_LOGI("Desktop layout moved %zu new screen(s) clear of the remembered arrangement "
                    "(%zu of %zu screens remembered)",
                    movedScreens, remembered, order.size());
            // What is on screen is no longer what the settings file describes, so re-capture it -
            // the same head-relative capture the drag-end and recenter paths use, behind the same
            // !m_desktopStreams.empty() guard - or the next connection would restore the
            // overlapping placement this just took apart. The remembered screens did not move, so
            // their entries come back as they were and only the new ones are written.
            if (!m_desktopStreams.empty())
                m_settings.desktopLayouts =
                    CaptureDesktopWindowLayouts(m_windows, m_desktopStreams, m_head);
            SaveSettings();
        }
    }
    if (Window* kb = m_windows.Find("keyboard"); kb && kb->visible) PlaceOrRestoreKeyboard(kb);
    RC_LOGI("Desktop layout: dist %.2f m width %.2f m height %.2f m curve %.2f",
            distance, width, monitorHeightOffset, m_settings.curvature);
    if (remembered > 0)
        RC_LOGI("Desktop layout restored %zu of %zu screens from the remembered arrangement",
                remembered, order.size());
}

// ---------------------------------------------------------------------------
// Frame
// ---------------------------------------------------------------------------

// The headset's microphone while RinCast is in the background (the Quest's home, another app,
// the headset asleep). The connection to the PC lives on its own thread, so before, a session
// kept recording there until it ended. Android lets one app at a time record well: a Quest Pro
// gave the next app that opened the microphone, Virtual Desktop say, a much quieter one until
// the headset restarted. Let go of it, and take it again when RinCast is back in front.
void App::ReleaseMicInBackground() {
    if (!m_mic.Running()) return;
    m_mic.SetMonitorPlayer(nullptr);
    m_mic.Stop();
    m_audio.SetMonitorEnabled(false);
    if (!m_settings.streamAudio) m_audio.Stop();
    m_micReleased = true;
    RC_LOGI("Microphone released while RinCast is in the background");
}

void App::UpdateBackgroundSleep() {
    if (m_mode == Mode::Home && m_client.GetState() == StreamClient::State::Idle && m_retryUntil <= 0.f) return;
    const int64_t now = rc::NowNs();
    if (m_bgSinceNs == 0) m_bgSinceNs = now;
    const int64_t elapsedNs = now - m_bgSinceNs;
    constexpr int64_t kSleepPauseVrNs = 5'000'000'000LL;
    constexpr int64_t kSleepDisconnectNs = 20'000'000'000LL;
    if (!m_bgVrPaused && elapsedNs >= kSleepPauseVrNs &&
        m_client.GetState() == StreamClient::State::Connected &&
        (m_mode == Mode::Vr || m_mode == Mode::LaunchingVr)) {
        m_bgVrPaused = true;
        m_client.SendControl({{"type", rc::msg::kStopVr}});
        RC_LOGI("Background sleep >= 5 s: sent kStopVr to pause VR stream");
    }
    if (ShouldRunBackgroundDisconnect(elapsedNs, kSleepDisconnectNs, m_disconnectRequested, m_client.GetState())) {
        rc::ReconnectCancel(m_retryUntil, m_reconnectAutoConnecting);
        {
            std::lock_guard lock(m_netMutex);
            ++m_cloudConnectionGeneration;
        }
        m_client.Disconnect();
        m_mic.SetMonitorPlayer(nullptr);
        m_mic.Stop();
        m_audio.Stop();
        {
            // Release scarce hardware MediaCodec slots immediately during sleep; GL/swapchain
            // resources are torn down once Frame() resumes DisconnectNow().
            std::map<uint8_t, std::shared_ptr<VideoDecoder>> oldDecoders;
            {
                std::lock_guard lock(m_decoderMutex);
                oldDecoders.swap(m_decoders);
                m_refChainBroken.clear();
            }
        }
        Platform::SetStreamingLocks(false);
        m_disconnectRequested = true;
        RC_LOGI("Background sleep >= 20 s: auto-disconnected and released streaming locks");
    }
}

void App::Frame() {
    const int64_t now = rc::NowNs();
    if (m_micReleased) {
        m_micReleased = false;
        if (m_settings.micPassthrough && m_client.GetState() == StreamClient::State::Connected) {
            const bool monitorActive = m_settings.micMonitor;
            m_audio.SetPcAudioEnabled(m_settings.streamAudio);
            if (monitorActive && !m_audio.Running()) m_audio.Start(!m_client.IsRemote() && !m_client.IsVpn());
            m_audio.SetMonitorEnabled(monitorActive);
            m_mic.SetMonitorPlayer(monitorActive ? &m_audio : nullptr);
            m_mic.Start([this](const uint8_t* d, size_t n) { m_client.SendAudio(d, n); });
        }
    } else if (m_client.GetState() == StreamClient::State::Connected) {
        const bool audioPolledByMic = m_settings.micPassthrough && m_mic.MonitoringPlayer(&m_audio);
        if (m_settings.micPassthrough) m_mic.PollRestart();
        if (!audioPolledByMic) m_audio.PollRestart();
    }
    if (m_bgSinceNs != 0) {
        if (m_bgVrPaused && !m_disconnectRequested &&
            m_client.GetState() == StreamClient::State::Connected &&
            (m_mode == Mode::Vr || m_mode == Mode::LaunchingVr)) {
            m_client.SendControl({{"type", rc::msg::kStartVr}});
            RC_LOGI("Resumed from background sleep: sent kStartVr to resume VR stream");
        }
        m_bgSinceNs = 0;
        m_bgVrPaused = false;
    }
    const float dt = std::clamp(float(now - m_lastFrameNs) / 1e9f, 0.001f, 0.1f);
    m_lastFrameNs = now;
    m_time += dt;
    if (!m_requestedStorage && m_time > 2.0f) {
        // A couple of seconds in, never before the first frames: PICO answers a permission
        // request by taking the screen over, and doing that during startup made updates look
        // broken (a black screen was all that showed).
        m_requestedStorage = true;
        std::vector<std::string> ask{"android.permission.RECORD_AUDIO"};
        if (m_settings.autoSendScreenshots) ask.push_back("android.permission.READ_EXTERNAL_STORAGE");
        Platform::RequestPermissions(ask);
        if (m_settings.autoSendScreenshots) m_storageNoticeAt = m_time + 5.f;
    }
    if (m_storageNoticeAt > 0 && m_time >= m_storageNoticeAt) {
        m_storageNoticeAt = -1;
        if (!Platform::ScreenshotStorageOk()) PostNotice(Tr("notice.storage"), "warning", "app.storage");
    }

    FrameState frame;
    // Lighthouse trackers calibrated against the headset (Space Calibrator) need a space that
    // stays put; the local floor moves whenever the headset recenters.
    m_xr.SetPreferStage(m_headset->PreferStageSpace() || m_settings.fixedPlaySpace);
    m_xr.KeepRefreshRate();
    FollowDisplayRate();
    if (!m_xr.BeginFrame(frame)) {
        ReleaseAllInputState(true);
        return;
    }
    const int64_t wokeNs = rc::NowNs();
    g_lastFrame = frame;
    g_haveFrame = true;
    const bool firstFrame = m_head.position.y == 0 && m_head.position.x == 0;
    m_head = frame.head;
    if (firstFrame) LayoutHome(true);
    if (m_xr.SpaceGeneration() != m_spaceGeneration) {
        m_spaceGeneration = m_xr.SpaceGeneration();
        Recenter();
    }

    m_input.Update(frame.predictedDisplayTime);
    if (const auto now = rc::NowNs(); now - m_batteryAt >= 1'000'000'000LL) {
        m_batteryAt = now;
        rc::BatteryPayload next{};
        next.magic = rc::kBatteryMagic;
        next.devices[0] = Platform::HeadsetBattery();
        for (int hand = 0; hand < 2; ++hand) next.devices[hand + 1] = m_input.ControllerBattery(hand);
        std::lock_guard batteryLock(m_batteryMutex);
        if (std::memcmp(&next, &m_battery, sizeof(next)) != 0)
            RC_LOGI("Battery HMD=%.3f/%u left=%.3f/%u right=%.3f/%u", next.devices[0].level, next.devices[0].flags,
                next.devices[1].level, next.devices[1].flags, next.devices[2].level, next.devices[2].flags);
        m_battery = next;
    }
    ProcessNetwork();
    if (m_problem != m_spokenProblem) {
        m_spokenProblem = m_problem;
        if (m_settings.readAloud && !m_problem.empty()) Platform::Speak("Connection problem. " + m_problem);
    }
    if (m_disconnectRequested) DisconnectNow();
    UpdateMode(dt);
    UpdateBody(frame);
    UpdateInput(frame, dt);
    if (m_client.GetState() == StreamClient::State::Connected) {
        UpdateTracking(frame);
    } else {
        // Neither is any use without a PC, and hand tracking runs slower with simultaneous on.
        m_headset->StopBody();
        m_headset->StopFace();
        m_headset->StopGaze();
        m_input.SetSimultaneous(false);
    }
    // xrEndFrame discards every layer on these frames; drawing into them only burns CPU/GPU time.
    if (!frame.shouldRender) {
        m_vrLatched = false;
        m_vrLatchNs = 0;
        m_displayDeltaApplied = 0;
        m_xr.EndFrame(frame, m_underlays, false, m_overlays, false, 0);
        m_submitNs = rc::NowNs();
        return;
    }
    // The monitors' pictures, for what is drawn with them below. The game's picture waits for
    // the late latch: nothing drawn in between needs it.
    m_vrLatched = false;
    m_vrLatchNs = 0;
    LatchVideo(frame, false);

    // Environment / passthrough.
    const Environment env = EnvironmentFromKey(m_settings.environment);
    m_xr.SetPassthrough(env == Environment::Passthrough && m_mode != Mode::Vr);
    const bool passthroughHands = m_settings.passthroughHands && m_xr.PassthroughMaskSupported();
    m_hands.Update(m_input, frame.predictedDisplayTime,
                   m_mode != Mode::Vr || m_vrOverlay || passthroughHands);
    m_passthroughVertices.clear();
    m_passthroughIndices.clear();
    if (passthroughHands && frame.shouldRender) {
        m_hands.AppendPassthroughMesh(m_passthroughVertices, m_passthroughIndices);
        for (const auto& arm : m_passthroughArms) {
            if (!arm.valid) continue;
            AppendArmCapsule(arm.shoulder, arm.elbow, 0.075f, 0.05f, m_passthroughVertices, m_passthroughIndices);
            AppendArmCapsule(arm.elbow, arm.wrist, 0.05f, 0.035f, m_passthroughVertices, m_passthroughIndices);
        }
    }
    m_xr.UpdatePassthroughMask(m_passthroughVertices, m_passthroughIndices, frame.predictedDisplayTime);

    // During a game with nothing on top, drawing an empty eye layer over the stream would
    // only cost GPU time and heat. The performance overlay alone doesn't need it either: it
    // goes to the compositor as a layer of its own, redrawn when its numbers change. Drawing
    // both eye images every frame for it took enough GPU time that the headset started its
    // frames earlier, which added to the very latency it shows.
    Window* stats = m_windows.Find("stats");
    bool anyWindow = false;
    bool anyNonLayerWindow = false;
    for (const auto& w : m_windows.All()) {
        if (w.get() == stats) continue;
        const bool shown = w->visible || w->appear > 0.01f;
        anyWindow = anyWindow || shown;
        const bool uiLayerCandidate = m_settings.sharpLayers && w->kind == WindowKind::Ui &&
                                      (w->curveRadius == 0 || m_xr.CylinderLayers()) && w->rt.fbo && !w->removed;
        if (shown && !uiLayerCandidate) anyNonLayerWindow = true;
    }
    const bool vrClearStats = m_mode == Mode::Vr && m_vrHasFrame && m_warp <= 0.001f && !anyNonLayerWindow;
    const bool statsShown = stats && (stats->visible || stats->appear > 0.01f);
    const bool statsLayer = vrClearStats && statsShown && stats->visible;
    UpdateStatsLayer(stats, statsLayer, dt);
#ifdef RINCAST_PICO_LEGACY
    // Legacy PVR SDK has no OpenXR compositor layers: every frame composites VR + UI into the eye FBOs.
    (void)anyWindow;
    const bool uiLayer = true;
#else
    const bool vrClear = m_mode == Mode::Vr && m_vrHasFrame && !m_vrOverlay && m_warp <= 0.001f && !anyWindow;
    const bool uiLayer = !(vrClear && (!statsShown || m_statsLayerActive));
#endif
    m_xr.SetPerformanceLevels(m_mode == Mode::Vr && (uiLayer || m_vrHasFrame));
    m_keyboard.SetVisible(IsVisible("keyboard"));
    m_keyboard.SetDirectVk(m_client.GetState() == StreamClient::State::Connected && m_mode == Mode::Desktop);
    // SyncRedraw runs even while the keyboard is hidden so m_now never goes stale before a Flash()
    // from the settings page or the swipe probe.
    if (Window* kbw = m_windows.Find("keyboard")) {
        if (kbw->visible) m_keyboard.Size(*kbw);
        m_keyboard.SyncRedraw(*kbw, m_time);
    }
    m_windows.RenderCanvases(dt, m_time);
    if (anyWindow || statsShown || !m_uiLayers.empty()) UpdateUiLayers();
#ifdef RINCAST_PICO_LEGACY
    m_lateLatchNs = rc::NowNs();
    LatchVideo(frame, true);
    {
        const double lead = double(m_xr.ToMonotonicNs(frame.predictedDisplayTime) - m_lateLatchNs);
        if (lead > 0 && lead < 1e8) m_latchLeadNs = m_latchLeadNs > 0 ? m_latchLeadNs * 0.95 + lead * 0.05 : lead;
    }
    if (m_mode == Mode::Vr && m_settings.frameGeneration && !m_vrLatched) GenerateFrame(frame);
#endif
    if (frame.shouldRender && frame.viewsValid && uiLayer) {
        RenderEyes(frame, dt);
        // The GPU starts on the eye images now instead of when the frame is handed in, so the
        // game's picture, drawn last, isn't queued behind work that could already be done.
        glFlush();
    }
    SteerVrTiming(frame);
#ifndef RINCAST_PICO_LEGACY
    // Late latch: the game's picture is picked up here and nowhere earlier, as the last thing
    // before the frame is handed in, and frames decoded while we rendered still make it into
    // this frame's compositor layers (VR stream, monitor layers) instead of waiting a whole
    // frame. The headset starts our frame just early enough for everything from here on to be
    // done in time: whatever sits between this and xrEndFrame is time a picture waits.
    // A test of exactly that (debug.rincast.prelatch_ms): work added before the pickup. If
    // "woken ... before the display" in the log grows by as much, the headset counts all of
    // the frame, and what runs before the pickup today is worth moving out of it.
    if (m_debugPreLatchMs > 0 && m_mode == Mode::Vr) {
        const int64_t until = rc::NowNs() + int64_t(m_debugPreLatchMs * 1e6f);
        while (rc::NowNs() < until) {
        }
    }
    m_lateLatchNs = rc::NowNs();
    LatchVideo(frame, true);
    {
        const double lead = double(m_xr.ToMonotonicNs(frame.predictedDisplayTime) - m_lateLatchNs);
        if (lead > 0 && lead < 1e8) m_latchLeadNs = m_latchLeadNs > 0 ? m_latchLeadNs * 0.95 + lead * 0.05 : lead;
    }
    // A decoded frame earns a fresh budget for the empty display slots that follow it.
    // DecideFrameGeneration spends that budget only when a moved frame can actually be drawn.
    if (m_mode == Mode::Vr && m_settings.frameGeneration && !m_vrLatched) GenerateFrame(frame);
#endif
    if (frame.viewsValid) {
        BuildLayers(frame, frame.shouldRender && frame.viewsValid && uiLayer);
    } else {
        m_underlays.clear();
        m_overlays.clear();
    }
    const bool alpha = m_xr.PassthroughActive() || !m_underlays.empty();
    // ROUND19 E1 probe: only VR frames may ask for an earlier display slot; every other commit
    // passes 0, which multiplies out to the untouched displayTime.
    m_displayDeltaApplied = m_mode == Mode::Vr ? m_displayDeltaFile : 0;
#ifdef RINCAST_PICO_LEGACY
    // In pure VR (no UI/overlay/stats composited on top), hand DIATW the PC's renderPose so
    // hardware Async TimeWarp reprojects the ~40 ms pipeline latency smoothly to display time.
    if (m_mode == Mode::Vr && m_vrHasFrame && !m_vrOverlay && m_warp <= 0.001f && !anyWindow && !statsShown) {
        const Pose head = SanitizePose(
            {{m_vrMeta.renderPose.orientation[0], m_vrMeta.renderPose.orientation[1],
              m_vrMeta.renderPose.orientation[2], m_vrMeta.renderPose.orientation[3]},
             {m_vrMeta.renderPose.position[0], m_vrMeta.renderPose.position[1], m_vrMeta.renderPose.position[2]}});
        const float ipd = m_vrMeta.ipd > 0.04f ? m_vrMeta.ipd : pico_legacy::kNeo2DefaultIpdM;
        const Pose eyePoses[2] = {
            pico_legacy::ComputeEyePose(head, 0, ipd),
            pico_legacy::ComputeEyePose(head, 1, ipd),
        };
        m_xr.SetVrRenderEyePoses(true, eyePoses);
    } else {
        m_xr.SetVrRenderEyePoses(false, nullptr);
    }
#endif
    m_xr.EndFrame(frame, m_underlays, alpha, m_overlays, uiLayer, m_displayDeltaApplied);
    m_submitNs = rc::NowNs();  // ROUND18 L8-TELEM: everything from here to the display time belongs to the runtime
    LogVrTiming(frame, wokeNs);
}

#ifndef GL_TIME_ELAPSED_EXT
#define GL_TIME_ELAPSED_EXT 0x88BF
#endif
#ifndef GL_GPU_DISJOINT_EXT
#define GL_GPU_DISJOINT_EXT 0x8FBB
#endif

// The GPU's time for the game's picture, measured on one frame at a time: a result is read
// when it is ready, a frame or two later, and never waited for.
void App::TimeVrDraw(bool begin) {
    if (!m_vrTimerChecked) {
        m_vrTimerChecked = true;
        const char* extensions = reinterpret_cast<const char*>(glGetString(GL_EXTENSIONS));
        if (extensions && std::strstr(extensions, "GL_EXT_disjoint_timer_query")) glGenQueries(1, &m_vrTimer);
    }
    if (!m_vrTimer) return;
    if (begin) {
        if (m_vrTimerPending) {
            GLuint available = 0;
            glGetQueryObjectuiv(m_vrTimer, GL_QUERY_RESULT_AVAILABLE, &available);
            if (!available) return;
            m_vrTimerPending = false;
            GLuint ns = 0;
            glGetQueryObjectuiv(m_vrTimer, GL_QUERY_RESULT, &ns);
            GLint disjoint = 0;
            glGetIntegerv(GL_GPU_DISJOINT_EXT, &disjoint);
            if (!disjoint) {
                m_timingGpuNs += double(ns);
                m_timingGpuFrames++;
            }
        }
        glBeginQuery(GL_TIME_ELAPSED_EXT, m_vrTimer);
        m_vrTimerRunning = true;
    } else if (m_vrTimerRunning) {
        glEndQuery(GL_TIME_ELAPSED_EXT);
        m_vrTimerRunning = false;
        m_vrTimerPending = true;
    }
}

void App::LogVrTiming(const FrameState& frame, int64_t wokeNs) {
    const int64_t now = rc::NowNs();
    if (m_mode != Mode::Vr) {
        m_timingLogNs = now;
        m_timingFrames = m_timingGpuFrames = 0;
        m_timingWakeLeadNs = m_timingLatchNs = m_timingSubmitNs = m_timingGpuNs = 0;
        m_submitLitSumMs = 0;
        m_submitLitFrames = 0;
        m_flowDisplays = m_flowShown = m_flowLate = 0;
        m_diagFlowDisplays = m_diagFlowShown = m_diagFlowLate = 0;
        m_flowGenerated = 0;
        m_generatedFramesWindow = 0;
        m_genFramesPrevSlot = m_generatedFrames;
        m_flowDecodedStart = 0;
        m_flowDecodeMaxMs = 0;
        m_generationWindow.Reset();
        m_generationDiag.ResetWindow();
        m_generationDiag.last = {};
        g_noMotionOmittedPacket = 0;
        m_latchDiag.ResetWindow();
        m_gpuSyncDiag.ResetWindow();
        m_zeroSampleCount = 0;
        m_motionPackets = m_motionPacketFailures = 0;
        m_motionFailureCounts[0] = m_motionFailureCounts[1] = m_motionFailureCounts[2] = m_motionFailureCounts[3] = 0;
        for (uint32_t& count : m_motionHeaderFailures) count = 0;
        m_motionFailure = 0;
        m_vrMetadataBytes = m_motionMetadataBytes = 0;
        m_lastMotionHeader = {};
        m_generatedLogNs = now;
        m_decSamples.Reset();  // TASK-DEC-PERCENTILE-2026-11-20 §1.3: same boundary as the flow window
        m_flowSlackMs.clear();
        m_flowWaiting[0] = m_flowWaiting[1] = m_flowWaiting[2] = 0;
        m_flowSlips = 0;
        return;
    }
    if (m_vrLatchNs) {
        m_timingWakeLeadNs += double(m_xr.ToMonotonicNs(frame.predictedDisplayTime) - wokeNs);
        m_timingLatchNs += double(m_vrLatchNs - wokeNs);
        m_timingSubmitNs += double(now - m_vrLatchNs);
        m_timingFrames++;
        // ROUND18 L8-TELEM: the runtime's own share, xrEndFrame's return to this frame's display
        // time. Same drop bounds as AddStages: a small negative is a clock offset, beyond that
        // the reading is worthless.
        const double submitLitMs = double(m_xr.ToMonotonicNs(frame.predictedDisplayTime) - m_submitNs) / 1e6;
        if (submitLitMs >= 0 && submitLitMs < 1000) {
            m_submitLitSumMs += submitLitMs;
            m_submitLitFrames++;
        } else if (submitLitMs < 0 && submitLitMs > -2) {
            m_submitLitFrames++;
        }
    }
    m_flowDisplays++;
    m_diagFlowDisplays++;
    if (m_vrLatched) {
        m_flowShown++;
        m_diagFlowShown++;
    }
    // TASK-POLICY-FIX-TESTS-2026-11-20 §B: a slot with no new picture where
    // GenerateFrame still drew is an extrapolated one. m_generatedFrames moves
    // at most once per slot and only in GenerateFrame, so a change since the
    // previous slot means this slot drew - counted here, in the same window as
    // the other buckets, instead of reading m_generatedFrames across its own
    // (5 s, separately clocked) reset inside GenerateFrame.
    else if (m_generatedFrames != m_genFramesPrevSlot) m_flowGenerated++;
    m_genFramesPrevSlot = m_generatedFrames;
    const int64_t flowWindowStartNs = m_timingLogNs;
    if (now - flowWindowStartNs < 5'000'000'000LL) return;
    m_timingLogNs = now;
    if (now - m_generatedLogNs >= 5'000'000'000LL) {
        const double secs = double(now - m_generatedLogNs) / 1e9;
        const double flowSecs = double(now - flowWindowStartNs) / 1e9;
        const double shownFps = flowSecs > 0 ? double(m_flowShown) / flowSecs : 0.0;
        double streamFps = 0;
        if (const auto vrIt = m_serverStats.find("vr"); vrIt != m_serverStats.end()) {
            streamFps = JsonDouble(*vrIt, "fps", 0.0);
        }
        const auto& stats = m_generationWindow;
        const uint32_t rejected = stats.attempts - stats.generated;
        const auto reason = [&](rc::GenerationRejectReason r) { return stats.rejected[size_t(r)]; };
        RC_LOGI("Frame generation: %.0f/s generated, %.0f/s shown of %.0f Hz, stream %.0f fps, %.0f%% skipped "
                "(cap %.1f, field: %d moving, mean %d, spread %d, far %d, coherent %d, global %d); "
                "attempts %u, quota-blocked %u, rejected %u, reasons inconsistent %u no-motion %u missing-frame %u "
                "missing-swapchain %u invalid-timing %u invalid-field %u amount-small %u amount-cap %u texture %u draw %u; "
                "motion packets %u, failures %u, last-failure %d",
                stats.GeneratedFps(secs), shownFps, m_xr.RefreshRate(), streamFps,
                stats.attempts ? 100.0 * rejected / double(stats.attempts) : 0.0,
                m_lastGenCap, m_motionGateMoving, m_motionGateMean, m_motionGateSpread, m_motionGateFar,
                m_motionGateCoherent, m_motionGateGlobal, stats.attempts, stats.quotaBlocked, rejected,
                reason(rc::GenerationRejectReason::InconsistentMotion), reason(rc::GenerationRejectReason::NoMotion),
                reason(rc::GenerationRejectReason::MissingFrame), reason(rc::GenerationRejectReason::MissingSwapchain),
                reason(rc::GenerationRejectReason::InvalidMotionTiming), reason(rc::GenerationRejectReason::InvalidField),
                reason(rc::GenerationRejectReason::AmountTooSmall), reason(rc::GenerationRejectReason::AmountAboveCap),
                reason(rc::GenerationRejectReason::TextureUnavailable), reason(rc::GenerationRejectReason::DrawFailed),
                m_motionPackets, m_motionPacketFailures, m_motionFailure);
        const auto& diag = m_generationDiag;
        const auto& latchDiag = m_latchDiag;
        const char* lastPath = diag.last.path == rc::GenerationPath::Kept ? "kept"
                                 : diag.last.path == rc::GenerationPath::External ? "external" : "none";
        const double motionAgeMs = m_vrMeta.trackingTimestampNs
                                        ? double(now - int64_t(m_vrMeta.trackingTimestampNs)) / 1e6
                                        : 0.0;
        RC_LOGI("VR generation diagnostics: calls %u, attempts %u, quota-blocked %u, generated %u, acquire-failed %u, "
                "draw-failed %u, release-failed %u; state enabled %d, latched %d, hasFrame %d, swapchain %d, "
                "outstanding %d, output %dx%d, field %dx%d block %d, metadata %zu bytes, motionMetadata %zu bytes, "
                "motionGrid %ux%u block %u previous %llu, motionAge %.1f ms, "
                "moves %d, consistent %d, externalReady %d, upscaled %d; last reason %s, path %s, amount %.3f, cap %.2f; "
                "latch no-image %u, metadata-missing %u, swapchain-missing %u, acquire-failed %u, release-failed %u; "
                "motion failures short-header %u, invalid-header %u, invalid-runs %u, omitted %u; "
                "header width-zero %u, height-zero %u, block-zero %u, timestamp-nonadvancing %u, unknown %u; "
                "last-header-failure track %llu prev %llu grid %ux%u block %u",
                diag.calls, diag.attempts, diag.quotaBlocked, diag.generated, diag.acquireFailed, diag.drawFailed,
                diag.releaseFailed, int(m_settings.frameGeneration), int(m_vrLatched), int(m_vrHasFrame),
                int(VrSwapchainReady()), int(VrSwapchainAcquired()),
                m_vrSplitEyes ? m_vrEyeSwapchains[0].width * 2 : m_vrSwapchain.width,
                m_vrSplitEyes ? m_vrEyeSwapchains[0].height : m_vrSwapchain.height,
                m_motionWidth, m_motionHeight, m_motionBlock, m_vrMetadataBytes, m_motionMetadataBytes,
                m_lastMotionHeader.gridWidth, m_lastMotionHeader.gridHeight, m_lastMotionHeader.blockSize,
                static_cast<unsigned long long>(m_lastMotionHeader.previousTimestampNs), motionAgeMs, int(m_motionMoves),
                int(m_motionConsistent), int(m_scene.ExternalGenerationReady()), int(m_vrUpscaled),
                rc::GenerationRejectReasonName(diag.last.reason), lastPath, diag.last.amount, diag.last.cap,
                latchDiag.noImage, latchDiag.metadataMissing, latchDiag.swapchainMissing, latchDiag.acquireFailed,
                latchDiag.releaseFailed, m_motionFailureCounts[1], m_motionFailureCounts[2], m_motionFailureCounts[3],
                m_motionFailureCounts[0],
                m_motionHeaderFailures[0], m_motionHeaderFailures[1], m_motionHeaderFailures[2],
                m_motionHeaderFailures[3], m_motionHeaderFailures[4],
                static_cast<unsigned long long>(m_lastMotionFailureTrackingNs),
                static_cast<unsigned long long>(m_lastMotionFailureHeader.previousTimestampNs),
                m_lastMotionFailureHeader.gridWidth, m_lastMotionFailureHeader.gridHeight,
                m_lastMotionFailureHeader.blockSize);
        // Separate line: splits no-motion rejects into "no usable motion packet" (decode/truncation
        // failure), "valid field that reports no motion", and "legally omitted by PC" (0 B payload),
        // plus generated frames drawn under forced cadence.
        if (diag.attempts > 0) {
            RC_LOGD("VR generation split: no-motion missing-pkt %u, still-field %u; forced-generated %u; omitted-pkt %u",
                    diag.noMotionMissingPacket, diag.noMotionStillField, diag.forcedGenerated,
                    g_noMotionOmittedPacket);
        }
        // Separate line again: the two above keep their fields and order untouched.  "already-complete"
        // is the runtime's implicit sync having been enough on its own; "blocked" is this build holding
        // the hand-back until the draws really finished; the tail is how much later the right eye lands
        // than the left in the split path.
        if (m_gpuSyncDiag.releases > 0) {
            const auto& sync = m_gpuSyncDiag;
            RC_LOGD("VR swapchain GPU sync: releases %u, already-complete %u, blocked %u, timed-out %u, fence-failed %u; "
                    "wait mean %.2f ms, max %.2f ms over %u blocked; right-eye tail after left complete mean %.2f ms, "
                    "max %.2f ms over %u samples",
                    sync.releases, sync.alreadyComplete, sync.blocked, sync.timedOut, sync.fenceFailed,
                    sync.blocked ? double(sync.waitNsTotal) / double(sync.blocked) / 1e6 : 0.0,
                    double(sync.waitNsMax) / 1e6, sync.blocked,
                    sync.skewSamples ? double(sync.skewNsTotal) / double(sync.skewSamples) / 1e6 : 0.0,
                    double(sync.skewNsMax) / 1e6, sync.skewSamples);
        }
        // Separate line: fields/order of the two lines above are untouched.  Only in a
        // zero-generation window.  mB=0 means "no motion field" and ALONE cannot separate
        // mailbox miss / PC oversize rollback / PC motion disabled — correlate ts (the
        // headsetTargetNs the PC wrote into VrFrameMetadata) with the PC's own frame records.
        // f is the wire sequence only: it is NOT the PC producer's counter.
        // Worth=false, timing/field, consistency and clock/quota gating are unambiguous
        // from reason+flags alone.  seq orders the samples inside this window.
        if (stats.attempts > 0 && stats.generated == 0 && m_zeroSampleCount > 0) {
            char line[1024] = "VR gen zero-window trace:";
            size_t used = std::strlen(line);
            for (uint8_t i = 0; i < m_zeroSampleCount; ++i) {
                const ZeroGenSample& s = m_zeroSamples[i];
                int n = std::snprintf(line + used, sizeof(line) - used,
                        " [f=%u seq=%u ts=%llu r=%s fl=0x%x mB=%u since=%.1f sm=%.1f amt=%.2f cap=%.2f]",
                        s.frameIndex, s.localSeq, static_cast<unsigned long long>(s.trackingTimestampNs),
                        rc::GenerationRejectReasonName(rc::GenerationRejectReason(s.reason)),
                        unsigned(s.flags), unsigned(s.motionBytes), s.sinceMs, s.smoothMs, s.amount, s.cap);
                if (n <= 0 || size_t(n) >= sizeof(line) - used) break;
                used += size_t(n);
            }
            RC_LOGI("%s", line);
        }
        m_generationWindow.Reset();
        m_generationDiag.ResetWindow();
        g_noMotionOmittedPacket = 0;
        m_latchDiag.ResetWindow();
        m_gpuSyncDiag.ResetWindow();
        m_zeroSampleCount = 0;
        m_motionPackets = m_motionPacketFailures = 0;
        m_motionFailureCounts[0] = m_motionFailureCounts[1] = m_motionFailureCounts[2] = m_motionFailureCounts[3] = 0;
        for (uint32_t& count : m_motionHeaderFailures) count = 0;
        m_motionFailure = 0;
        m_generatedLogNs = now;
    }
    uint32_t decoded = 0;
    {
        std::lock_guard lock(m_decoderMutex);
        auto it = m_decoders.find(rc::kVrStreamId);
        if (it != m_decoders.end() && it->second) decoded = it->second->DecodedFrames();
    }
    if (m_flowDisplays && decoded >= m_flowDecodedStart && m_flowDecodedStart) {
        // Decoded but never shown: skipped to catch up (see VideoDecoder::Latch). A display
        // without a new picture either got an extrapolated frame or repeats the last one.
        // TASK-POLICY-FIX-TESTS-2026-11-20 §B: the buckets are disjoint and sum to the
        // window - shown (a newly latched decoded picture was drawn) + generated (an
        // extrapolated frame was drawn) + repeated (a pure reprojection of the last
        // picture) == displays.
        const int n = int(decoded - m_flowDecodedStart);
        RC_LOGI("VR frame flow over %d displays: %d decoded, %d shown, %d generated, %d never shown, %d repeated, "
                "%d decoded after their latch; slowest decode %.1f ms",
                m_flowDisplays, n, m_flowShown, m_flowGenerated, std::max(0, n - m_flowShown),
                m_flowDisplays - m_flowShown - m_flowGenerated, m_flowLate, m_flowDecodeMaxMs);
        // How far ahead poses are predicted, and where that time goes (the last second's stages).
        std::string stages;
        for (int i = 0; i < kStageCount; i++) {
            if (m_stats.stageMs[i] < 0) continue;
            char part[48];
            snprintf(part, sizeof(part), "%s%s %.1f", stages.empty() ? "" : ", ", kLatencyStages[i].key, m_stats.stageMs[i]);
            stages += part;
        }
        RC_LOGI("VR prediction: %.1f ms past the display time, %.1f ms from the pose to its display; %s",
                m_pipelineLatencyMs, m_stats.latencyMs, stages.empty() ? "stages not measured yet" : stages.c_str());
    }
    if (m_flowSlackMs.size() >= 20) {
        // When frames were decoded against the late latch: what the margin has to cover. Folded
        // into one display period, from 20% of one early to 80% late against the target, so a
        // frame later than that reads as early; "after it" below is the part that can be told.
        std::sort(m_flowSlackMs.begin(), m_flowSlackMs.end());
        const auto at = [&](double part) { return m_flowSlackMs[size_t(part * double(m_flowSlackMs.size() - 1))]; };
        RC_LOGI("VR frame arrival: decoded %.1f ms before the latch in the middle, 5%% of frames under %.1f ms, 1%% under "
                "%.1f ms, the latest %.1f ms (below 0: after it); margin %.1f ms, %s; taken with 0, 1, 2 newer pictures "
                "waiting: %d, %d, %d; the PC let them run out %d times",
                at(0.5), at(0.05), at(0.01), m_flowSlackMs.front(), m_phaseMarginNs / 1e6,
                m_queueWanted ? "one picture may wait" : "no picture meant to wait", m_flowWaiting[0],
                m_flowWaiting[1], m_flowWaiting[2], m_flowSlips);
    }
    if (now - m_poseWaitAtNs < 5'000'000'000LL)
        RC_LOGD("VR poses: held back %.1f ms before sending; on the PC they waited %.1f ms for SteamVR to take "
                "them, the 2%% that waited least %.1f ms (below 0: missed one)",
                m_poseHoldNs / 1e6, double(m_poseWaitNs) / 1e6, double(m_poseWaitLowNs) / 1e6);
    m_flowSlackMs.clear();
    m_flowWaiting[0] = m_flowWaiting[1] = m_flowWaiting[2] = 0;
    m_flowSlips = 0;
    m_flowDecodedStart = decoded;
    m_flowDisplays = m_flowShown = m_flowLate = 0;
    m_flowGenerated = 0;
    m_flowDecodeMaxMs = 0;
    m_decSamples.Reset();  // TASK-DEC-PERCENTILE-2026-11-20 §1.3: the sampler's window ends with the flow window's
    if (m_timingFrames) {
        const double n = m_timingFrames * 1e6;
        RC_LOGI("VR frame timing at %.0f Hz: woken %.1f ms before the display, the picture picked up %.2f ms after "
                "waking and handed in %.2f ms later, drawn in %.2f ms of GPU time (%d measured)",
                m_xr.RefreshRate(), m_timingWakeLeadNs / n, m_timingLatchNs / n, m_timingSubmitNs / n,
                m_timingGpuFrames ? m_timingGpuNs / (m_timingGpuFrames * 1e6) : 0.0, m_timingGpuFrames);
    }
    m_timingFrames = m_timingGpuFrames = 0;
    m_timingWakeLeadNs = m_timingLatchNs = m_timingSubmitNs = m_timingGpuNs = 0;
}

void App::StartStickCalibration() {
    const auto available = [&](int hand) {
        const HandInput& in = m_input.Hand(hand);
        return in.thumbstickActive && !in.isHand;
    };
    const bool linked = m_settings.linkStickDeadzone;
    if ((linked && (!available(0) || !available(1))) || (!linked && !available(0) && !available(1))) {
        PostNotice(Tr("ctrl.calibrationUnavailable"), "warning");
        return;
    }
    for (int hand = 0; hand < 2; hand++) {
        m_stickCalibration[hand] = {};
        if (available(hand)) m_stickCalibration[hand].Start();
    }
}

void App::CancelStickCalibration() {
    for (auto& calibration : m_stickCalibration) calibration.active = false;
}

bool App::StickCalibrationActive() const {
    return m_stickCalibration[0].active || m_stickCalibration[1].active;
}

bool App::StickCalibrationActive(int hand) const {
    return hand >= 0 && hand < 2 && m_stickCalibration[hand].active;
}

float App::StickCalibrationProgress() const {
    return std::max(StickCalibrationProgress(0), StickCalibrationProgress(1));
}

float App::StickCalibrationProgress(int hand) const {
    return hand >= 0 && hand < 2 ? std::clamp(m_stickCalibration[hand].samples / float(kStickCalibrationFrames), 0.f, 1.f) : 0.f;
}

void App::UpdateStickCalibration() {
    const auto available = [&](int hand) {
        const HandInput& in = m_input.Hand(hand);
        return in.thumbstickActive && !in.isHand;
    };
    bool changed = false;
    bool failed = false;
    bool succeeded = false;
    const bool linked = m_settings.linkStickDeadzone;
    for (int hand = 0; hand < 2; hand++) {
        auto& calibration = m_stickCalibration[hand];
        if (!calibration.active) continue;
        if (!available(hand)) {
            calibration = {};
            failed = true;
            if (linked) break;
            continue;
        }
        calibration.Observe(m_input.Hand(hand).thumbstick);
        if (calibration.active) continue;
        if (!calibration.CanApply()) {
            calibration = {};
            failed = true;
            if (linked) break;
            continue;
        }
        if (linked) {
            succeeded = true;
            continue;
        }
        const float suggested = calibration.SuggestedDeadzone();
        float& setting = hand == 0 ? m_settings.leftStickDeadzone : m_settings.rightStickDeadzone;
        if (setting != suggested) {
            setting = suggested;
            changed = true;
        }
        calibration = {};
        succeeded = true;
    }
    if (linked && failed) {
        for (auto& calibration : m_stickCalibration) calibration = {};
        PostNotice(Tr("ctrl.calibrationFailed"), "warning");
        return;
    }
    if (linked && StickCalibrationActive()) return;
    if (linked && succeeded) {
        const float linkedDeadzone = std::max(m_stickCalibration[0].SuggestedDeadzone(), m_stickCalibration[1].SuggestedDeadzone());
        if (m_settings.leftStickDeadzone != linkedDeadzone || m_settings.rightStickDeadzone != linkedDeadzone) {
            m_settings.leftStickDeadzone = m_settings.rightStickDeadzone = linkedDeadzone;
            changed = true;
        }
        for (auto& calibration : m_stickCalibration) calibration = {};
    }
    if (changed) SaveSettings();
    if (failed) PostNotice(Tr("ctrl.calibrationFailed"), "warning");
    if (succeeded) PostNotice(Tr("ctrl.calibrationDone"));
}

// How long the left menu key has to be held to open the quick bar (vr-overlay). Both modes use
// it, and it is the same 0.6 s the other long presses in this file use - the R3 recenter, the
// A+B chord and the tracked-hand pinch hold - so one hold length means one thing everywhere.
// UX P2-13: this replaced a 400 ms double-press window that only Desktop mode had.
constexpr float kMenuLongPressS = 0.6f;
// Tracked hands have no X key, so a held left pinch summons the keyboard. The hold length
// mirrors the 0.6 s the other long presses in this file use.
//
// UX P2-11: the pinch STRENGTH is no longer thresholded here. It used to be compared against a
// 0.65f constant of its own, which read HandInput::pinch raw - and on the Facebook/Quest hand
// path that is aim.pinchStrengthIndex straight from the runtime (xr/xr_input.cpp:963), with no
// deadband at all, so a hand resting near the threshold toggled the hold on and off every frame
// and the 0.6 s timer kept restarting. The ray's own triggerDown already carries the 0.65 engage
// / 0.35 release hysteresis this file applies to every other press, and on that path
// HandInput::trigger IS pinchStrengthIndex, so reading it is the same signal with the deadband
// attached. On PICO's fallback path FilterFallbackPinch already clamps an engaged pinch to
// >= 0.66f and a released one to <= 0.30f, so triggerDown tracks that filter exactly and the
// behavior there is unchanged. There is still no band where the hold counts a pinch too weak to
// click, because it is now literally the same bit the click uses.
constexpr float kHandPinchSummonHoldS = 0.6f;

void App::UpdateInput(const FrameState& frame, float dt) {
    UpdateStickCalibration();
    const bool uiActive = m_mode != Mode::Vr || m_vrOverlay;
    for (int h = 0; h < 2; h++) {
        const HandInput& in = m_input.Hand(h);
        auto& r = m_rays[h];
        const bool was = r.triggerDown;
        const bool wasGrip = r.gripDown;
        r.valid = uiActive && in.active && in.aimValid;
        r.isHand = in.isHand;
        r.origin = in.aim.position;
        // Steady the pointer when it's nearly still (more so for tracked hands), without
        // lag when it really moves.
        {
            const Vec3 target = in.aim.Forward();
            Vec3& smooth = m_smoothDir[h];
            if (!std::isfinite(smooth.x) || !std::isfinite(smooth.y) || !std::isfinite(smooth.z)) smooth = target;
            const Vec3 delta = target - smooth;
            const float moved = std::sqrt(delta.x * delta.x + delta.y * delta.y + delta.z * delta.z);
            const float baseFollow = std::clamp((in.isHand ? 0.12f : 0.3f) + moved * (in.isHand ? 18.f : 40.f), 0.f, 1.f);
            const float follow = baseFollow >= 1.f ? 1.f : (1.f - std::pow(1.f - baseFollow, dt * 72.f));
            smooth = r.valid ? smooth + delta * follow : target;
            const float len = std::sqrt(smooth.x * smooth.x + smooth.y * smooth.y + smooth.z * smooth.z);
            r.dir = (std::isfinite(len) && len > 0.001f) ? smooth * (1.f / len) : target;
        }
        r.triggerDown = was ? in.trigger > 0.35f : in.trigger > 0.65f;
        r.triggerPressed = r.triggerDown && !was;
        r.triggerReleased = !r.triggerDown && was;
        if (in.isHand) {
            r.gripDown = r.triggerDown;
            r.gripPressed = r.triggerPressed;
            r.gripReleased = r.triggerReleased;
        } else {
            r.gripDown = wasGrip ? in.squeeze > 0.35f : in.squeeze > 0.65f;
            r.gripPressed = r.gripDown && !wasGrip;
            r.gripReleased = !r.gripDown && wasGrip;
        }
        const Vec2 uiStick = ApplyThumbstickDeadzone(in.thumbstick, m_settings.StickDeadzone(h));
        const float uiMag = static_cast<float>(StickMagnitude(uiStick));
        r.scroll = uiStick.y * SmoothStep(0.12f, 0.20f, uiMag) * m_settings.scrollSpeed;
        r.push = uiStick.y;
        r.resize = uiStick.x;

        // Left menu: a LONG press opens the quick bar (vr-overlay) - the overlay with the
        // microphone switch in VR, the same quick bar in Desktop. In VR a short press stays with
        // SteamVR; in Desktop it opens the home menu, where quality and the old taskbar actions
        // live.
        //
        // UX P2-13: Desktop used to open the quick bar on a DOUBLE press instead. Two things were
        // wrong with that. It was a second, unrelated gesture for one target, so no help string
        // could be true in both modes and help.input10 had to be worded per mode. And because it
        // fired on the second RELEASE, the gesture had to run the pinned release-edge home toggle
        // twice and rely on the pair cancelling out - any asymmetry in that pairing flashed the
        // home menu on top of the quick bar. One long press in both modes removes the second
        // gesture and the cancellation, and makes the help line mode-independent.
        if (m_mode == Mode::Vr) {
            if (in.menu) {
                m_handState[h].menuHeld += dt;
                // 0.6f is spelled out rather than named: tools/test-headset-layer-contracts.py
                // pins the literal `m_handState[h].menuHeld >= 0.6f` (kMenuLongPressS is the same
                // value, used by the A+B chord below, which the pin does not cover).
                if (!m_handState[h].menuLongFired && m_handState[h].menuHeld >= 0.6f) {
                    m_handState[h].menuLongFired = true;
                    ToggleWindow("vr-overlay", !m_vrOverlay);
                }
            } else {
                m_handState[h].menuHeld = 0;
                m_handState[h].menuLongFired = false;
            }
        } else if (m_mode == Mode::Desktop) {
            if (in.menu) {
                m_handState[h].menuHeld += dt;
                // Only the LEFT key opens the quick bar; the right one stays a short-press home
                // toggle. Mirrors the VR branch above, including firing while the key is still
                // down rather than on a release.
                if (h == 0 && !m_handState[h].menuLongFired && m_handState[h].menuHeld >= 0.6f) {
                    m_handState[h].menuLongFired = true;
                    // m_vrOverlay stays false in Desktop mode on purpose (it only gates the VR
                    // clear-to-black and the VR ray path), so follow the window itself.
                    ToggleWindow("vr-overlay", !IsVisible("vr-overlay"));
                    // Clear the held-key flag so the release edge below cannot ALSO run the home
                    // toggle on top of the quick bar this just opened. The assignment at the end
                    // of this loop body keeps it clear for the rest of the hold (it ANDs in
                    // !menuLongFired), so on the release frame the pinned `m_handState[h].menu`
                    // guard around screens::ToggleMenu reads false. Zero home flash, and that
                    // pinned line is byte-for-byte what it was.
                    m_handState[h].menu = false;
                }
            } else {
                if (m_handState[h].menu) screens::ToggleMenu(*this);
                m_handState[h].menuHeld = 0;
                m_handState[h].menuLongFired = false;
            }
        } else {
            m_handState[h].menuHeld = 0;
            if (!in.menu) m_handState[h].menuLongFired = false;
            if (in.menu && !m_handState[h].menu && !m_handState[h].menuLongFired) screens::ToggleMenu(*this);
        }
        // A long press that already fired holds `menu` false until the key comes up, so the
        // Desktop release edge above sees a key that was never held and does not toggle home on
        // top of the quick bar. In every other case this is exactly `in.menu`, as it always was:
        // menuLongFired is only ever set by the two long-press branches.
        m_handState[h].menu = in.menu && !m_handState[h].menuLongFired;
    }
    // Left X button: single press toggles the keyboard in Desktop mode.
    {
        const HandInput& left = m_input.Hand(0);
        const HandInput& right = m_input.Hand(1);
        // One action, two triggers: the X key on a controller and, on tracked hands that have
        // no X key at all, a held left pinch. Both run the same toggle, so both land on the
        // same placement decision (PlaceOrRestoreKeyboard's gaze-first rule).
        auto summonKeyboard = [this] { SummonKeyboard(); };
        const bool leftXPressed = m_mode == Mode::Desktop && left.active && !left.isHand &&
                                  left.primary && !left.secondary && !m_handState[0].primary;
        if (leftXPressed) summonKeyboard();
        // Tracked hands: hold the left pinch on empty space. Only there - on a monitor a pinch
        // is a click, a scroll or (held still past 0.6 s) the right-click UpdateDesktopMouse
        // already sends, and on a panel it is a button press or a window drag. m_hits carries
        // the previous frame's hit test, which is plenty for a 0.6 s hold.
        const bool leftPinching = m_mode == Mode::Desktop && left.active && left.isHand && left.aimValid &&
                                  m_rays[0].triggerDown;  // P2-11: the hysteresis'd pinch, not the raw one
        const bool pinchOnNothing = leftPinching && !m_windows.Dragging() && !m_hits[0].window;
        const float prevPinchHeld = m_handPinchHeld;
        m_handPinchHeld = pinchOnNothing ? m_handPinchHeld + dt : 0.f;
        if (!leftPinching) m_handPinchFired = false;  // a fresh hold is needed to fire again
        if (!m_handPinchFired && prevPinchHeld < kHandPinchSummonHoldS && m_handPinchHeld >= kHandPinchSummonHoldS) {
            m_handPinchFired = true;
            summonKeyboard();
            RC_LOGI("Keyboard summoned by a held left-hand pinch (strength %.2f)", double(left.pinch));
        }
        m_handState[0].primary = left.active && left.primary;
        m_handState[1].primary = right.active && right.primary;
        m_gripsHeld = 0.f;
        // L3 + R3 held 0.15 s: toggle performance stats overlay in VR or Desktop.
        const bool bothSticks = left.active && right.active && left.thumbstickClick && right.thumbstickClick;
        if (bothSticks) {
            m_sticksChord = true;
            for (auto& hs : m_handState) {
                hs.stickClickDown = false;
                hs.stickClickHeld = 0.f;
            }
        } else if (!left.thumbstickClick && !right.thumbstickClick) {
            m_sticksChord = false;
        }
        const float prevSticks = m_sticksHeld;
        m_sticksHeld = bothSticks ? m_sticksHeld + dt : 0.f;
        if (prevSticks < 0.15f && m_sticksHeld >= 0.15f && (m_mode == Mode::Vr || m_mode == Mode::Desktop)) {
            m_settings.showStats = !m_settings.showStats;
            ToggleWindow("stats", m_settings.showStats);
            SaveSettings();
        }
        // Desktop and VR: long-press R3 (0.6 s) to recenter the view. The VR menu no longer has a
        // recenter button, so this stick shortcut is the only controller way to recenter there.
        const bool r3Only = (m_mode == Mode::Desktop || m_mode == Mode::Vr) && right.active && right.thumbstickClick &&
                            !(left.active && left.thumbstickClick) && !m_sticksChord;
        const float prevR3 = m_r3Held;
        m_r3Held = r3Only ? m_r3Held + dt : 0.f;
        if (prevR3 < 0.6f && m_r3Held >= 0.6f) {
            m_r3Recentered = true;
            m_handState[1].stickClickDown = false;
            m_handState[1].stickClickHeld = 0.f;
            Recenter();
            if (m_settings.haptics) m_input.Vibrate(1, 0.35f, 0.03f);
        }
        if (!right.thumbstickClick) m_r3Recentered = false;
    }
    // One-handed route to the same quick bar for the right hand: hold A and B.

    // Both grips held: the keyboard, without hunting for the dock's button first.
    {
        const HandInput& left = m_input.Hand(0);
        const HandInput& right = m_input.Hand(1);
        const bool both = left.active && right.active && left.squeeze > 0.7f && right.squeeze > 0.7f;
        const float before = m_gripsHeld;
        m_gripsHeld = both ? m_gripsHeld + dt : 0.f;
        if (before < 0.5f && m_gripsHeld >= 0.5f && m_mode == Mode::Desktop) ToggleWindow("keyboard", !IsVisible("keyboard"));
    }
    // One-handed route to the same menu for the right hand: hold A and B.
    {
        const HandInput& right = m_input.Hand(1);
        const bool held = right.active && right.primary && right.secondary;
        const float before = m_abHeld;
        m_abHeld = held ? m_abHeld + dt : 0.f;
        if (before < kMenuLongPressS && m_abHeld >= kMenuLongPressS) {
            if (m_mode == Mode::Vr) {
                ToggleWindow("vr-overlay", !m_vrOverlay);
            } else if (m_mode == Mode::Desktop) {
                // UX P2-13: the chord exists to reach the left menu key's action one-handedly,
                // and that action is now the quick bar in BOTH modes - so the chord follows it
                // instead of opening the home menu in Desktop and the bar in VR. Same window test
                // as the Desktop long press, because m_vrOverlay stays false outside VR.
                ToggleWindow("vr-overlay", !IsVisible("vr-overlay"));
            } else {
                screens::ToggleMenu(*this);
            }
        }
    }

    {
        struct RayDiagState {
            bool initialized = false;
            int mode = -1;
            bool focused = false;
            bool uiActive = false;
            bool desktopInput = false;
            bool dragging = false;
            bool rayValid[2] = {false, false};
            bool handActive[2] = {false, false};
            bool aimValid[2] = {false, false};
            bool isHand[2] = {false, false};
            bool operator!=(const RayDiagState& o) const {
                return initialized != o.initialized || mode != o.mode || focused != o.focused ||
                       uiActive != o.uiActive || desktopInput != o.desktopInput || dragging != o.dragging ||
                       rayValid[0] != o.rayValid[0] || rayValid[1] != o.rayValid[1] ||
                       handActive[0] != o.handActive[0] || handActive[1] != o.handActive[1] ||
                       aimValid[0] != o.aimValid[0] || aimValid[1] != o.aimValid[1] ||
                       isHand[0] != o.isHand[0] || isHand[1] != o.isHand[1];
            }
        };
        static RayDiagState s_rayDiag;
        RayDiagState next{};
        next.initialized = true;
        next.mode = int(m_mode);
        next.focused = m_xr.Focused();
        next.uiActive = uiActive;
        next.desktopInput = m_settings.desktopInput;
        next.dragging = m_windows.Dragging();
        for (int h = 0; h < 2; h++) {
            const HandInput& in = m_input.Hand(h);
            next.rayValid[h] = m_rays[h].valid;
            next.handActive[h] = in.active;
            next.aimValid[h] = in.aimValid;
            next.isHand[h] = in.isHand;
        }
        if (s_rayDiag != next) {
            RC_LOGI("Input rays: mode=%d focused=%d uiActive=%d desktopInput=%d drag=%d "
                    "L(ray=%d act=%d aim=%d hand=%d) R(ray=%d act=%d aim=%d hand=%d)",
                    next.mode, int(next.focused), int(next.uiActive), int(next.desktopInput), int(next.dragging),
                    int(next.rayValid[0]), int(next.handActive[0]), int(next.aimValid[0]), int(next.isHand[0]),
                    int(next.rayValid[1]), int(next.handActive[1]), int(next.aimValid[1]), int(next.isHand[1]));
            s_rayDiag = next;
        }
    }

    const Window* prevDragged = m_windows.DraggedWindow();
    if (!prevDragged) RememberDesktopDragPoses();
    m_windows.Update(m_rays, m_head, dt, m_time, m_hits);
    const Window* nowDragged = m_windows.DraggedWindow();
    // Taskbar visible: the bar and the desktop windows are one piece. Drag either one and
    // the other follows, including the head-tilt facing used while dragging.
    // Taskbar hidden: the desktop window moves by itself.
    if (!prevDragged && nowDragged) BeginDesktopDragLink(nowDragged);
    if (nowDragged) ApplyDesktopDragLink(nowDragged);
    if (prevDragged && !nowDragged) m_dockDragLink.active = false;
    // P9: this tidy-up used to run only while the gaze was near level (|forward.y| <= 0.25), which
    // is exactly when a reclined user is not - and lying down is the case that most needs two
    // dragged screens pushed apart, because there is no desk edge to line them up against. The
    // shared reclined state lets that case through. Deliberately NOT PlaceUsesHeadFrame(): that
    // also opens the gate on a steep gaze, and SharedPlaceSteep() is only advanced by a placement
    // call, so it can still be latched from a moment the user looked up - which would change the
    // standing behaviour this gate has always had. `reclined` is fed every frame by
    // WindowManager::Update, so it is current here.
    //
    // UX P2-14: the gaze test is a STRICT `<`, not `<=`. UpdateSteepHysteresis exits steep on
    // `absY < 0.25f`, so at absY == 0.25f exactly an already-latched steep state STAYS latched -
    // and PlaceInFront then places in the head's own frame while this gate, admitting the
    // boundary, measured the arc in the world's. That is the measure-zero mismatch the review
    // caught: one head angle out of continuum-many where the two frames disagreed, which is
    // exactly the disagreement the paragraph above says `reclinedDrag` alone was chosen to
    // avoid. With `<`, whenever the gate passes on the gaze test the very next
    // UpdateSteepHysteresis call inside PlaceInFront sees absY < 0.25f and clears steep from
    // either state, so the measurement frame and the placement frame are provably the same.
    // (The alternative was to gate on rv::PlaceUsesHeadFrame() instead; the strict comparison was
    // chosen because it keeps this gate independent of a latched SharedPlaceSteep(), which is the
    // property the existing comment above relies on.)
    const bool reclinedDrag = rv::SharedPlaceReclined().reclined;
    if (prevDragged && !m_windows.Dragging() && m_mode == Mode::Desktop &&
        prevDragged->id.rfind("monitor-", 0) == 0 && m_desktopStreams.size() >= 2 &&
        (std::fabs(m_head.Forward().y) < 0.25f || reclinedDrag)) {
        // After manually dragging or resizing a desktop monitor, nudge overlapping neighbors
        // outward along the horizontal arc while keeping the user's edited monitor stationary.
        struct MonEntry {
            Window* w;
            float yawDeg;
            float dist;
            float heightOff;
            bool isAnchor;
        };
        // The arc has to be measured in the frame the nudge is then applied in: PlaceInFront below
        // places along the head's own up when the head is reclined and along the world's when it is
        // not. Measuring in the world's frame and placing in the head's would push a screen along
        // an axis rolled by the head, and the two screens would still overlap. `reclinedDrag` alone
        // is the right selector - when it is set, PlaceInFront's own `steep || reclined` test is
        // necessarily true too, and when it is clear the gate only passed on a near-level gaze,
        // where PlaceInFront re-derives steep as false from that same gaze. Upright this reduces to
        // exactly what it was: upAxis is the world's up, the forward is flattened against it and
        // the height is the world y difference, all bit for bit.
        const bool headFrame = reclinedDrag;
        const Vec3 upAxis = headFrame ? m_head.Up() : Vec3{0, 1, 0};
        Vec3 fwd = m_head.Forward();
        if (!headFrame) fwd.y = 0;
        fwd = fwd - upAxis * Dot(fwd, upAxis);
        fwd = Length(fwd) > 1e-4f ? Normalize(fwd) : Vec3{0, 0, -1};
        const Vec3 rightAxis = Normalize(Cross(fwd, upAxis));
        std::vector<MonEntry> mons;
        for (const auto& [id, d] : m_desktopStreams) {
            Window* w = m_windows.Find("monitor-" + std::to_string(id));
            if (!w || !w->visible) continue;
            const Vec3 delta = w->pose.position - m_head.position;
            // Both components PlaceInFront writes back: the offset along upAxis, and the yaw
            // around it measured from fwd towards rightAxis (the sign convention its
            // AxisAngle(up, -yawDeg) undoes exactly).
            const float heightOff = Dot(delta, upAxis);
            const Vec3 horiz = delta - upAxis * heightOff;
            const float dist = std::max(0.35f, Length(horiz));
            const float yawRad = std::atan2(Dot(horiz, rightAxis), Dot(horiz, fwd));
            mons.push_back({w, yawRad * 180.f / kPi, dist, heightOff, w == prevDragged});
        }
        if (mons.size() >= 2) {
            std::sort(mons.begin(), mons.end(), [](const MonEntry& a, const MonEntry& b) { return a.yawDeg < b.yawDeg; });
            std::vector<float> yaws, widths, dists, heights, yCenters;
            int anchorIdx = -1;
            for (size_t i = 0; i < mons.size(); ++i) {
                yaws.push_back(mons[i].yawDeg);
                widths.push_back(mons[i].w->widthM);
                dists.push_back(mons[i].dist);
                heights.push_back(mons[i].w->HeightM());
                yCenters.push_back(mons[i].heightOff);
                if (mons[i].isAnchor) anchorIdx = int(i);
            }
            if (ResolveMonitorArcOverlap(yaws, widths, dists, 0.10f, anchorIdx, heights, yCenters)) {
                for (size_t i = 0; i < mons.size(); ++i) {
                    if (std::fabs(yaws[i] - mons[i].yawDeg) > 0.05f) {
                        mons[i].w->pose = WindowManager::PlaceInFront(m_head, mons[i].dist, yaws[i], mons[i].heightOff);
                    }
                }
            }
        }
    }
    if (prevDragged && !m_windows.Dragging() && m_mode == Mode::Desktop &&
        prevDragged->id.rfind("monitor-", 0) == 0) {
        PullPanelsInFrontOfMonitors();
        SaveDesktopLayout(prevDragged);
    }
    if (prevDragged && !m_windows.Dragging() && prevDragged->id == "keyboard") SaveKeyboardPose();
    if (m_settings.haptics && m_windows.ConsumeHaptic()) m_input.Vibrate(m_windows.HapticHand(), 0.15f, 0.015f);
    if (m_windows.UiContext().ConsumeHoverChange() && m_settings.haptics) m_input.Vibrate(m_windows.HapticHand(), 0.06f, 0.008f);
    if (const std::string speech = m_windows.UiContext().ConsumeSpeech(); m_settings.readAloud && !speech.empty()) Platform::Speak(speech);
    const bool uiClicked = m_windows.UiContext().ConsumeClick();
    if (uiClicked && m_settings.uiSounds) Platform::PlaySound(Platform::Sound::Click);
    if (m_settings.haptics && uiClicked)
        m_input.Vibrate(m_windows.HapticHand(), 0.35f, 0.025f);

    // ---- PC mouse from laser over a monitor ----
    auto releaseButtonUp = [&](int buttonIndex) {
        m_client.SendControl({{"type", rc::msg::kMouseButton}, {"button", buttonIndex}, {"down", false}});
    };
    rv::DesktopMouseButtonState* mouseStates[2] = {&m_handState[0], &m_handState[1]};
    if (m_mode != Mode::Desktop || m_windows.Dragging() || !m_xr.Focused()) {
        rv::SyncDesktopMouseHands(mouseStates, m_lastMouseHand, -1, false, releaseButtonUp);
        for (int h = 0; h < 2; h++) {
            m_handState[h].secondaryHeld = 0.f;
            m_handState[h].chord = false;
            m_handState[h].stickClickDown = false;
            m_handState[h].stickClickHeld = 0.f;
        }
        return;
    }
    const int prevMouseHand = m_lastMouseHand;
    int mouseHand = -1;
    if (m_settings.desktopInput) {
        const auto hitsVideo = [&](int h) {
            if (m_windows.IsHandCapturedByUi(h)) return false;
            const WindowHit& hit = m_hits[h];
            return hit.window && hit.window->kind == WindowKind::Video && hit.zone == HitZone::Content;
        };
        const int prev = std::clamp(m_lastMouseHand, 0, 1);
        const int other = 1 - prev;
        const HandInput& otherIn = m_input.Hand(other);
        const bool prevHolding = m_handState[prev].trigger || m_handState[prev].secondary || m_rays[prev].triggerDown;
        const bool otherActing = m_rays[other].triggerDown || otherIn.secondary;
        if (hitsVideo(prev) && (prevHolding || !otherActing || !hitsVideo(other))) {
            mouseHand = prev;
        } else {
            for (int h = 1; h >= 0; h--) {
                if (hitsVideo(h) && (mouseHand < 0 || m_rays[h].triggerDown)) mouseHand = h;
            }
        }
        if (mouseHand >= 0) m_lastMouseHand = mouseHand;
    }
    rv::SyncDesktopMouseHands(mouseStates, prevMouseHand, mouseHand,
                              mouseHand >= 0 && m_input.Hand(mouseHand).isHand, releaseButtonUp);
    for (int h = 0; h < 2; h++) {
        if (h != mouseHand) {
            m_handState[h].secondaryHeld = 0.f;
            m_handState[h].chord = false;
            m_handState[h].stickClickDown = false;
            m_handState[h].stickClickHeld = 0.f;
        }
    }
    if (mouseHand < 0) return;
    const WindowHit& hit = m_hits[mouseHand];
    if (hit.window->id.rfind("monitor-", 0) != 0) return;
    const int streamId = std::atoi(hit.window->id.c_str() + 8);
    const HandInput& in = m_input.Hand(mouseHand);
    auto& st = m_handState[mouseHand];
    float sendU = hit.uv.x;
    float sendV = hit.uv.y;
    if (!in.isHand) {
        rv::ApplyDesktopClickStabilizer(st, m_rays[mouseHand].triggerPressed, m_rays[mouseHand].triggerDown, dt,
                                        hit.window->aspect, sendU, sendV);
    }
    rc::PointerPayload p{};
    p.monitorStreamId = uint8_t(streamId);
    p.visible = 1;
    p.u = sendU;
    p.v = sendV;
    p.inputSeq = ++m_pointerSeq;
    m_client.SendPointer(p);
    auto button = [&](bool now, bool& prev, int index) {
        if (now != prev) {
            m_client.SendControl({{"type", rc::msg::kMouseButton}, {"button", index}, {"down", now}});
            if (now && m_settings.haptics) m_input.Vibrate(mouseHand, 0.25f, 0.02f);
            prev = now;
        }
    };
    if (in.isHand) {
        const bool down = m_rays[mouseHand].triggerDown;
        using Pinch = HandState::Pinch;
        if (down && !st.trigger) {
            st.pinch = Pinch::Undecided;
            st.pinchTime = 0;
            st.pinchStartV = st.pinchLastV = hit.uv.y;
        }
        const auto click = [&](int index) {
            m_client.SendControl({{"type", rc::msg::kMouseButton}, {"button", index}, {"down", true}});
            m_client.SendControl({{"type", rc::msg::kMouseButton}, {"button", index}, {"down", false}});
            if (m_settings.haptics) m_input.Vibrate(mouseHand, 0.25f, 0.02f);
        };
        if (down) {
            st.pinchTime += dt;
            if (st.pinch == Pinch::Undecided && std::fabs(hit.uv.y - st.pinchStartV) > 0.02f) st.pinch = Pinch::Scrolling;
            if (st.pinch == Pinch::Scrolling) {
                // The page follows the hand, as on a touch screen.
                m_client.SendControl({{"type", rc::msg::kMouseWheel}, {"dx", 0.f}, {"dy", (hit.uv.y - st.pinchLastV) * 24.f * m_settings.scrollSpeed}});
                st.pinchLastV = hit.uv.y;
            } else if (st.pinch == Pinch::Undecided && st.pinchTime > 0.6f) {
                click(1);
                st.pinch = Pinch::Done;
            }
        } else if (st.trigger && st.pinch == Pinch::Undecided) {
            click(0);
        }
        st.trigger = down;
        (void)frame;
        return;
    }
    button(m_rays[mouseHand].triggerDown, st.trigger, 0);
    // B right-clicks, a moment later: holding A and B opens the menu instead.
    const bool rightChordAllowed = (mouseHand == 1);
    if (rightChordAllowed && in.secondary && in.primary) st.chord = true;
    if (in.secondary) {
        st.secondaryHeld += dt;
    } else if (st.secondaryHeld > 0 && !st.secondary && !st.chord && !(rightChordAllowed && in.primary)) {
        // A quick tap, over before the wait ended: still a click.
        button(true, st.secondary, 1);
    }
    button(in.secondary && !st.chord && (st.secondary || st.secondaryHeld > 0.1f), st.secondary, 1);
    if (!in.secondary) {
        st.secondaryHeld = 0;
        if (!rightChordAllowed || !in.primary) st.chord = false;
    }
    // Defer middle-click until release on BOTH hands so starting an L3+R3 stats chord with
    // either stick (or holding R3 to recenter) never emits an unpaired MIDDLEDOWN to Windows.
    const bool middleSuppressed = m_sticksChord || (mouseHand == 1 && m_r3Recentered);
    const float middleLongPressSec = (mouseHand == 1) ? 0.6f : 0.f;
    rv::StepDeferredMiddleClick(st, in.thumbstickClick, dt, middleSuppressed, middleLongPressSec, [&] {
        button(true, st.stickClick, 2);
        button(false, st.stickClick, 2);
    });
    // Smooth scrolling: thumbstick -> wheel notches.
    const Vec2 deskStick = ApplyThumbstickDeadzone(in.thumbstick, m_settings.StickDeadzone(mouseHand));
    const float deskMag = static_cast<float>(StickMagnitude(deskStick));
    const float sy = deskStick.y * SmoothStep(0.15f, 0.25f, deskMag);
    const float sx = deskStick.x * SmoothStep(0.45f, 0.55f, deskMag);
    if (sy != 0 || sx != 0)
        m_client.SendControl({{"type", rc::msg::kMouseWheel},
                              {"dx", sx * dt * 8.f * m_settings.scrollSpeed},
                              {"dy", sy * dt * 12.f * m_settings.scrollSpeed}});
    (void)frame;
}

static void PutHead(rc::TrackingPayload& t, const Pose& p, const Vec3& lin, const Vec3& ang) {
    t.hmd.orientation[0] = p.orientation.x;
    t.hmd.orientation[1] = p.orientation.y;
    t.hmd.orientation[2] = p.orientation.z;
    t.hmd.orientation[3] = p.orientation.w;
    t.hmd.position[0] = p.position.x;
    t.hmd.position[1] = p.position.y;
    t.hmd.position[2] = p.position.z;
    std::memcpy(t.hmdLinearVelocity, &lin, sizeof(float) * 3);
    std::memcpy(t.hmdAngularVelocity, &ang, sizeof(float) * 3);
}

template <typename Controller>
static void PutGrip(Controller& c, const Pose& g, const Vec3& lin, const Vec3& ang) {
    c.pose.orientation[0] = g.orientation.x;
    c.pose.orientation[1] = g.orientation.y;
    c.pose.orientation[2] = g.orientation.z;
    c.pose.orientation[3] = g.orientation.w;
    c.pose.position[0] = g.position.x;
    c.pose.position[1] = g.position.y;
    c.pose.position[2] = g.position.z;
    std::memcpy(c.linearVelocity, &lin, sizeof(float) * 3);
    std::memcpy(c.angularVelocity, &ang, sizeof(float) * 3);
}

void App::PoseThread() {
#ifdef __ANDROID__
    setpriority(PRIO_PROCESS, gettid(), -10);  // best effort: match StreamClient for low pose wakeup jitter
#endif
    std::unique_lock lock(m_poseMutex);
    while (!m_poseThreadStop) {
        if (!m_heldPose) {
            m_poseCv.wait(lock);
            continue;
        }
        const int64_t wait = m_heldPose->sendAtNs - rc::NowNs();
        if (wait > 0) {
            m_poseCv.wait_for(lock, std::chrono::nanoseconds(wait));
            continue;
        }
        HeldPose p = *m_heldPose;
        m_heldPose.reset();
        lock.unlock();
        SendPose(p);
        lock.lock();
    }
}

// Head and controllers located again for the same display time, now that it is later: what
// the PC renders with is that much fresher, and predicted that much less far ahead.
void App::SendPose(HeldPose& p) {
    rc::TrackingPayload& t = p.t;
    if (p.relocateHead || p.relocateGrip[0] || p.relocateGrip[1]) {
        t.sampleTimeNs = uint64_t(rc::NowNs());
        Pose pose;
        Vec3 lin, ang;
        if (p.relocateHead && m_xr.LocateSpace(m_xr.ViewSpace(), p.target, pose, &lin, &ang)) PutHead(t, pose, lin, ang);
        for (int h = 0; h < 2; h++) {
            if (!p.relocateGrip[h]) continue;
            if (m_input.LocateGrip(h, p.target, pose, &lin, &ang)) PutGrip(t.controllers[h], pose, lin, ang);
            // The aim from the same moment as the grip, so the two stay together.
            if ((p.aim.validMask & (1u << h)) && m_input.LocateAim(h, p.target, pose))
                p.aim.poses[h] = {{pose.orientation.x, pose.orientation.y, pose.orientation.z, pose.orientation.w},
                                  {pose.position.x, pose.position.y, pose.position.z}};
        }
    }
    rc::BatteryPayload battery{};
    { std::lock_guard batteryLock(m_batteryMutex); battery = m_battery; }
    m_client.SendTracking(t, p.hasGaze ? &p.gaze : nullptr, &battery, &p.aim);
    std::lock_guard lock(m_trackingSentMutex);
    m_trackingSent[t.targetDisplayTimeNs] = int64_t(t.sampleTimeNs);
    while (m_trackingSent.size() > 512) m_trackingSent.erase(m_trackingSent.begin());
}

// The PC's report of how long poses waited there for SteamVR. Held back by that much, they
// would arrive just in time; the 2% that waited least are kept 1 ms early, as Wi-Fi delays
// some packets more than others, and one that misses leaves the game a pose a frame old.
void App::OnPoseWait(const json& m) {
    const int64_t period = JsonInt64(m, "periodNs", 0);
    m_poseWaitNs = JsonInt64(m, "waitNs", 0);
    m_poseWaitLowNs = JsonInt64(m, "lowNs", 0);
    m_poseWaitAtNs = rc::NowNs();
    if (!m_debugPoseHold || period <= 0) {
        m_poseHoldNs = 0;
        return;
    }
    // Later in steps, earlier at once. Each report already counts the hold it was sent with.
    const double move = double(m_poseWaitLowNs) - 1e6;
    m_poseHoldNs = std::clamp(m_poseHoldNs + (move > 0 ? 0.5 * move : move), 0.0, 0.7 * double(period));
}

void App::UpdateTracking(const FrameState& frame) {
    static int64_t lastProfilesNs = 0;
    const int64_t now = rc::NowNs();
    if (now - lastProfilesNs > 1'000'000'000LL) {
        lastProfilesNs = now;
        m_client.SendControl({{"type", rc::msg::kControllerProfiles},
                              {"controllerProfiles", {m_input.ControllerProfilePath(0), m_input.ControllerProfilePath(1)}}});
    }
    // Predict to when the PC's frame for this pose will reach the display.
    const XrTime target = frame.predictedDisplayTime + XrTime(m_pipelineLatencyMs * 1e6);
    HeldPose held;
    held.target = target;
    rc::TrackingPayload& t = held.t;
    t.sampleTimeNs = uint64_t(rc::NowNs());
    t.targetDisplayTimeNs = uint64_t(m_xr.ToMonotonicNs(target));
    Pose head;
    Vec3 lin, ang;
    if (m_xr.LocateSpace(m_xr.ViewSpace(), target, head, &lin, &ang)) {
        t.flags |= rc::kTrackHmdValid;
        PutHead(t, head, lin, ang);
        held.relocateHead = true;
    }
    HandInput predicted[2];
    m_input.Locate(target, predicted);
    for (int h = 0; h < 2; h++) {
        const HandInput& in = m_input.Hand(h);
        auto& c = t.controllers[h];
        if (!in.active) {
            // A controller held still goes to sleep after a while, and stops being tracked. Told
            // so, SteamVR took it away and games lost it (out of view) until it was moved again.
            // It stays where it was last seen instead, as it does in the headset's own home.
            if (m_haveControllerPose[h]) {
                c.flags = rc::kCtrlConnected | rc::kCtrlPoseValid;
                c.pose = m_controllerPose[h];
            }
            continue;
        }
        c.flags = rc::kCtrlConnected;
        rc::Pose joints[rc::kHandJointCount];
        const auto sendBones = [&] {
            rc::HandSkeletonPayload bones{};
            bones.hand = uint8_t(h);
            rc::HandJointsToBones(h, joints, bones.bones);
            m_client.SendHandSkeleton(bones);
        };
        const bool handJointsLocated =
            in.active && in.isHand && m_settings.handsInGames && m_mode == Mode::Vr &&
            (m_input.LocateHandJoints(h, target, joints) ||
             m_input.LocateHandJoints(h, frame.predictedDisplayTime, joints));
        // Hand tracking blinking out while the hand is still the input: the hand rides it out
        // (HandSwitchConfig::handLostHoldNs) where it was last seen, which needs that pose.
        const bool handHeld = in.handLost && m_haveHandPose[h];
        const VrHandPacketPolicy handPolicy = DecideVrHandPacket(
            in.active, in.isHand, m_settings.handsInGames, m_mode == Mode::Vr, handJointsLocated, m_vrOverlay,
            handHeld, in.releaseController);
        if (handPolicy.releaseController) {
            // No live controller or hand remains after a tracking dropout. Zero flags and inputs;
            // unlike holdLastController, do not restore a stale pose or kCtrlConnected.
            c = {};
            continue;
        }
        if (handPolicy.holdLastController) {
            // This is a fresh zero-initialized payload every frame (HeldPose is a local, its
            // TrackingPayload value-initialized), so nothing from an earlier frame can leak;
            // the zeros are spelled out for what they are: a controller that isn't the input
            // now must not press anything. (An earlier comment here claimed the payload was
            // reused across frames - it never was.)
            c.flags = 0;
            c.buttons = 0;
            c.trigger = 0.f;
            c.grip = 0.f;
            c.thumbstick[0] = c.thumbstick[1] = 0.f;
            // A controller held still goes to sleep, or bare hands are active while handsInGames
            // is off (e.g. headset UI pinch or PICO OS hand takeover): keep the controller where
            // it was last seen without setting kCtrlHandTracked or leaking hand pinches.
            if (m_haveControllerPose[h]) {
                c.flags = rc::kCtrlConnected | rc::kCtrlPoseValid;
                c.pose = m_controllerPose[h];
            }
            continue;
        }
        c.flags = rc::kCtrlConnected;
        const bool playingWithHand = handPolicy.emitHandTracked;
        // Only the fingers matter here: the bones are placed relative to the palm, so a slower
        // hand can't shake against the controller. The hand runs at about 30 Hz in this mode,
        // so don't ask it to predict as far ahead as the controller.
        if (in.held && m_input.LocateHandJoints(h, frame.predictedDisplayTime, joints)) sendBones();
        if (playingWithHand && handJointsLocated) {
            c.flags |= rc::kCtrlPoseValid | rc::kCtrlHandTracked;
            c.pose = rc::HandDevicePose(h, joints[0]);
            m_handPose[h] = c.pose;
            m_haveHandPose[h] = true;
            sendBones();
        } else if (playingWithHand) {
            // The hand is still the input but its joints weren't located this frame: keep it
            // where it was last seen, as the hand (kCtrlHandTracked), so the PC keeps the hand
            // device up instead of swapping in the controller and back - SteamVR rebinds every
            // app each way. No bones go out: the PC shows the hand open, never frozen around
            // whatever it was doing.
            c.flags |= rc::kCtrlPoseValid | rc::kCtrlHandTracked;
            c.pose = m_handPose[h];
        } else if (predicted[h].gripValid) {
            c.flags |= rc::kCtrlPoseValid;
            PutGrip(c, predicted[h].grip, predicted[h].gripLinearVelocity, predicted[h].gripAngularVelocity);
            if (!in.isHand) {
                m_controllerPose[h] = c.pose;
                m_haveControllerPose[h] = true;
                held.relocateGrip[h] = true;
            }
        } else if (!in.isHand && m_haveControllerPose[h]) {
            c.flags |= rc::kCtrlPoseValid;  // tracking lost for a moment: where it was last seen
            c.pose = m_controllerPose[h];
        }
        // Don't leak clicks on the desktop or the overlay into a game still running behind them,
        // and don't guess at a hand whose tracking is out this frame: its last pinch is gone.
        const bool gameInput = handPolicy.sendGameInput && !handPolicy.handLost;
        if (gameInput) {
            uint32_t b = 0;
            if (h == 0) {
                if (in.primary) b |= rc::kBtnX;
                if (in.secondary) b |= rc::kBtnY;
                if (in.touchPrimary) b |= rc::kTouchX;
                if (in.touchSecondary) b |= rc::kTouchY;
                if (in.menu) b |= rc::kBtnMenu;
            } else {
                const bool menuChord = in.primary && in.secondary;  // hold both: RinCast's menu
                if (in.primary && !menuChord) b |= rc::kBtnA;
                if (in.secondary && !menuChord) b |= rc::kBtnB;
                if (in.touchPrimary) b |= rc::kTouchA;
                if (in.touchSecondary) b |= rc::kTouchB;
            }
            if (in.thumbstickClick) b |= rc::kBtnThumbstick;
            if (in.touchThumbstick) b |= rc::kTouchThumbstick;
            if (in.touchTrigger) b |= rc::kTouchTrigger;
            if (in.touchThumbrest) b |= rc::kTouchThumbrest;
            if (in.trigger > 0.85f) b |= rc::kBtnTrigger;
            if (in.squeeze > 0.85f) b |= rc::kBtnGrip;
            c.buttons = b;
            c.trigger = in.trigger;
            c.grip = in.squeeze;
            const Vec2 stick = ApplyThumbstickDeadzone(in.thumbstick, m_settings.StickDeadzone(h));
            c.thumbstick[0] = stick.x;
            c.thumbstick[1] = stick.y;
            if (playingWithHand && handJointsLocated) {
                // A fist closes the fingers that would otherwise read as pinches.
                c.grip = rc::HandGrip(joints);
                if (c.grip > 0.85f) c.buttons |= rc::kBtnGrip;
                if (c.grip < 0.5f) {
                    if (in.pinchMiddle > 0.85f) c.buttons |= h == 0 ? rc::kBtnX : rc::kBtnA;
                    if (in.pinchRing > 0.85f) c.buttons |= h == 0 ? rc::kBtnY : rc::kBtnB;
                }
            }
        } else {
            // Overlay open, desktop mode, or a hand its tracking dropped out on: neutrals. (The
            // payload is zero-initialized each frame, so these state what is sent, they don't
            // undo a reuse that never happened.)
            c.buttons = 0;
            c.trigger = 0.f;
            c.grip = 0.f;
            c.thumbstick[0] = c.thumbstick[1] = 0.f;
        }
    }
    // Where the eyes look, for foveated encoding. Now rather than predicted: eyes jump, and the
    // PC keeps every pixel of a square around it.
    const bool foveate = m_settings.gazeFoveation && m_mode == Mode::Vr && GazeSupported();
    if (!foveate) {
        m_headset->StopGaze();
    } else if (!m_gazePermissionAsked) {
        m_gazePermissionAsked = true;
        Platform::RequestPermissions(m_headset->GazePermissions());
    }
    held.hasGaze = foveate && ReadGaze(frame.predictedDisplayTime, held.gaze);
    // Where each controller points, for the native controller profiles on the PC. Controllers
    // only: a tracked hand's aim comes with its joints.
    for (int h = 0; h < 2; h++) {
        if (!m_input.Hand(h).active || !predicted[h].aimValid || !(t.controllers[h].flags & rc::kCtrlPoseValid) ||
            (t.controllers[h].flags & rc::kCtrlHandTracked))
            continue;
        held.aim.validMask |= 1u << h;
        const auto& p = predicted[h].aim;
        held.aim.poses[h] = {{p.orientation.x, p.orientation.y, p.orientation.z, p.orientation.w}, {p.position.x, p.position.y, p.position.z}};
    }
    // Held back only while the PC says how long poses wait there (SteamVR games); otherwise
    // sent at once, as it always was.
    if (!m_debugPoseHold || m_mode != Mode::Vr || now - m_poseWaitAtNs > 3'000'000'000LL) m_poseHoldNs = 0;
    const bool hold = m_poseHoldNs >= 300'000;
    held.sendAtNs = int64_t(t.sampleTimeNs) + int64_t(m_poseHoldNs);
    std::optional<HeldPose> previous;
    {
        std::lock_guard lock(m_poseMutex);
        previous = std::exchange(m_heldPose, std::nullopt);
        if (hold) m_heldPose = held;
    }
    if (previous) SendPose(*previous);  // this frame came before the last one's packet went: now
    if (hold) {
        m_poseCv.notify_one();
    } else {
        held.relocateHead = held.relocateGrip[0] = held.relocateGrip[1] = false;  // just located
        SendPose(held);
    }
    UpdateFace(frame);
}

bool App::ReadGaze(XrTime time, rc::GazePayload& out) {
    if (m_headset->GazeSupported(m_xr) && m_headset->ReadGaze(m_xr, time, out)) return true;
#ifdef RINCAST_PICO_LEGACY
    // On Neo 2, XrInput::LocateGaze calls the same Pvr_GetEyeTrackingData; don't double-poll.
    return false;
#endif
    float d[3];
    if (!m_input.LocateGaze(time, d)) return false;
    // One gaze for both eyes: plenty to place the sharp square.
    out.flags = rc::kGazeLeftValid | rc::kGazeRightValid;
    for (int eye = 0; eye < 2; eye++) std::memcpy(out.gaze[eye], d, sizeof(d));
    return true;
}

void App::UpdateBody(const FrameState& frame) {
    const bool body = m_settings.bodyTracking && m_mode == Mode::Vr &&
                      m_client.GetState() == StreamClient::State::Connected && m_headset->BodySupported(m_xr);
    const bool arms = m_settings.passthroughHands && m_settings.passthroughArms &&
                      m_xr.PassthroughMaskSupported() && m_headset->ArmsSupported(m_xr);
    const bool tracking = body || arms;
    m_passthroughArms[0] = m_passthroughArms[1] = {};
    // Stop body tracking before simultaneous tracking starts, and the other way round.
    if (!tracking) m_headset->StopBody();
    m_input.SetSimultaneous(m_settings.fingersWithControllers && m_mode == Mode::Vr &&
                            !(tracking && m_headset->BodyExcludesFingers()));
    if (!tracking) return;
    if (!m_bodyPermissionAsked) {
        m_bodyPermissionAsked = true;
        Platform::RequestPermissions(m_headset->BodyPermissions());
    }
    rc::BodyTrackingPayload b{};
    // For the current frame rather than the stream's prediction: body estimates are the
    // headset's own best guess already, and fail when asked far ahead.
    if (body && m_headset->LocateBody(m_xr, frame.predictedDisplayTime, b)) m_client.SendBody(b);
    if (arms) m_headset->LocateArms(m_xr, frame.predictedDisplayTime, m_passthroughArms);
}

void App::UpdateFace(const FrameState& frame) {
    const bool face = m_settings.faceTracking && m_mode == Mode::Vr && m_headset->FaceSupported(m_xr);
    if (!face) {
        m_headset->StopFace();
        return;
    }
    if (!m_facePermissionAsked) {
        m_facePermissionAsked = true;
        Platform::RequestPermissions(m_headset->FacePermissions());
    }
    rc::FaceTrackingPayload f{};
    if (m_headset->ReadFace(m_xr, frame.predictedDisplayTime, f)) m_client.SendFace(f);
}

// Whether the motion field is worth warping a picture by. A block's motion is one
// translation, so warping only looks right when the picture mostly moves as one: a pan or a
// translate. Judging that:
//   - matches that jumped further than a fast pan (repeating text, fences, flat areas) are not
//     motion: they are dropped before anything is counted.
//   - rotation and zoom spread the vectors in every direction, so few of them stay close to
//     the field's own mean; a pan keeps them together.
// The counts go to the log, so a gate that skips too much can be seen for what it is.
struct MotionGate {
    bool worth = false;
    int moving = 0;  // blocks with any motion left
    int mean = 0;    // the field's mean vector, in units
    int spread = 0;  // blocks far from that mean
    int far = 0;     // matches dropped as too far to be motion
};
static MotionGate JudgeMotionField(std::vector<int8_t>& grid, int w, int h) {
    MotionGate g;
    if (w < 1 || h < 1 || grid.size() < size_t(w) * size_t(h) * 2) return g;
    const auto mag = [](int v) { return v < 0 ? -v : v; };
    constexpr int kFarUnits = 12;  // 48 px in one frame: a wrong match, not motion
    for (size_t i = 0; i < grid.size(); i += 2) {
        if (mag(grid[i]) > kFarUnits || mag(grid[i + 1]) > kFarUnits) {
            g.far++;
            grid[i] = grid[i + 1] = 0;
        }
    }
    long sx = 0, sy = 0;
    for (size_t i = 0; i < grid.size(); i += 2) {
        if (!grid[i] && !grid[i + 1]) continue;
        g.moving++;
        sx += grid[i];
        sy += grid[i + 1];
    }
    if (g.moving < 2) return g;
    const int mx = int(sx / g.moving), my = int(sy / g.moving);
    g.mean = mag(mx) + mag(my);
    for (size_t i = 0; i < grid.size(); i += 2) {
        if (!grid[i] && !grid[i + 1]) continue;
        if (mag(grid[i] - mx) + mag(grid[i + 1] - my) > 2 + g.mean / 2) g.spread++;
    }
    g.worth = g.spread <= g.moving * 3 / 4;
    return g;
}

void App::ReadMotion(const std::vector<uint8_t>& metadata) {
    m_motionMoves = false;
    m_motionConsistent = false;
    m_motionFrameNs = 0;
    m_motionFailure = 0;
    // Only what follows the frame's own metadata is the motion packet. Counting the whole buffer
    // made the log's motionMetadata field equal to metadata in every line, and made the zero-
    // generation sample's "had a motion packet" flag true for the frames that carry none - which
    // is exactly the case that sample exists to explain.
    const size_t base = sizeof(rc::VrFrameMetadata) + (m_vrFoveated ? sizeof(rc::VrFoveationMetadata) : 0);
    m_motionMetadataBytes = metadata.size() > base ? metadata.size() - base : 0;
    m_motionGateMoving = m_motionGateMean = m_motionGateSpread = m_motionGateFar = 0;
    m_motionGateCoherent = m_motionGateGlobal = 0;
    if (!m_settings.frameGeneration) return;
    ++m_motionPackets;
    rc::HeadsetMotionState state{m_motionMoves, m_motionConsistent, m_motionWidth, m_motionHeight,
                                 m_motionBlock, m_motionFrameNs, m_motionIntervalSmoothNs,
                                 std::move(m_motionGrid)};
    const rc::MotionDecodeResult res =
        rc::DecodeVrMotionMetadata(true, m_vrFoveated, m_vrMeta.trackingTimestampNs, metadata, state);
    m_motionGrid = std::move(state.grid);
    if (res.omitted) {
        ++m_motionFailureCounts[0];
        return;
    }
    if (res.failureStage != 1) {
        const rc::MotionHeader h = res.header;
        m_lastMotionHeader = h;
    }
    if (res.failureStage != 0) {
        ++m_motionPacketFailures;
        if (res.failureStage == 1) ++m_motionFailureCounts[1];
        if (res.failureStage == 2) {
            ++m_motionFailureCounts[2];
            m_lastMotionFailureHeader = res.header;
            m_lastMotionFailureTrackingNs = m_vrMeta.trackingTimestampNs;
            if (res.headerFailure & rc::kMotionHeaderZeroWidth) ++m_motionHeaderFailures[0];
            if (res.headerFailure & rc::kMotionHeaderZeroHeight) ++m_motionHeaderFailures[1];
            if (res.headerFailure & rc::kMotionHeaderZeroBlock) ++m_motionHeaderFailures[2];
            if (res.headerFailure & rc::kMotionHeaderNonAdvancingTimestamp) ++m_motionHeaderFailures[3];
            if (res.headerFailure & uint8_t(~rc::kMotionHeaderFailureMask)) ++m_motionHeaderFailures[4];
        }
        else if (res.failureStage == 3) ++m_motionFailureCounts[3];
        m_motionFailure = res.failureStage;
        return;
    }
    m_motionWidth = state.width;
    m_motionHeight = state.height;
    m_motionBlock = state.block;
    m_motionFrameNs = state.frameNs;
    m_motionIntervalSmoothNs = state.intervalSmoothNs;
    m_motionConsistent = state.consistent;
    m_motionMoves = state.moves;
    m_motionGateMoving = res.gate.moving;
    m_motionGateMean = res.gate.mean;
    m_motionGateSpread = res.gate.spread;
    m_motionGateFar = res.gate.farRejected;
    m_motionGateCoherent = res.gate.coherent;
    m_motionGateGlobal = res.gate.global;
    if (res.uploadMotion) m_scene.UploadMotion(m_motionGrid.data(), m_motionWidth, m_motionHeight);
}

// The legacy PVR backend's swapchains are single-buffered (ReleaseImage is a no-op) and it blocks
// on a whole-frame fence inside EndFrame, before the timeWarp reads the images, so it needs no
// fence of its own here.
static GLsync MakeReleaseFence() {
#ifdef RINCAST_PICO_LEGACY
    return nullptr;
#else
    return glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE, 0);
#endif
}

// The compositor may only get an image whose draws have completed; glFlush alone only promises
// they were issued.  Mirrors the legacy PICO backend's fence discipline, but polls first so a
// runtime whose implicit sync is already strict costs nothing and proves it in the log.
void App::SyncGpuBeforeRelease(const GLsync* fences, int count) {
#ifdef RINCAST_PICO_LEGACY
    (void)fences;
    (void)count;
#else
    auto& d = m_gpuSyncDiag;
    ++d.releases;
    for (int i = 0; i < count; ++i) {
        if (!fences[i]) {
            ++d.fenceFailed;
            for (int j = 0; j < count; ++j)
                if (fences[j]) glDeleteSync(fences[j]);
            glFinish();
            return;
        }
    }
    const int clampedCount = std::min(count, 2);
    bool pending[2] = {false, false};
    for (int i = 0; i < clampedCount; ++i)
        pending[i] = glClientWaitSync(fences[i], GL_SYNC_FLUSH_COMMANDS_BIT, 0) == GL_TIMEOUT_EXPIRED;
    if (!pending[0] && !pending[1]) {
        ++d.alreadyComplete;
        for (int i = 0; i < count; ++i) glDeleteSync(fences[i]);
        return;
    }
    // LAT-1: 1 = poll_only (non-blocking A/B mode; still deletes all sync objects).
    if (m_vrGpuSyncMode == 1) {
        for (int i = 0; i < count; ++i) glDeleteSync(fences[i]);
        return;
    }
    ++d.blocked;
    const int64_t waitStartNs = rc::NowNs();
    int64_t afterLeftNs = waitStartNs;
    int64_t afterRightNs = waitStartNs;
    bool timedOut = false;
    if (m_vrGpuSyncMode == 2) {
        // LAT-1: 2 = single_tail_wait (only wait on the last pending fence).
        const int lastIdx = (clampedCount == 2 && pending[1]) ? 1 : 0;
        if (pending[lastIdx] &&
            glClientWaitSync(fences[lastIdx], GL_SYNC_FLUSH_COMMANDS_BIT, 50'000'000ULL) == GL_TIMEOUT_EXPIRED) {
            timedOut = true;
        }
    } else {
        for (int i = 0; i < clampedCount; ++i) {
            if (!pending[i]) continue;
            if (glClientWaitSync(fences[i], GL_SYNC_FLUSH_COMMANDS_BIT, 50'000'000ULL) == GL_TIMEOUT_EXPIRED) timedOut = true;
            const int64_t doneNs = rc::NowNs();
            if (i == 0) afterLeftNs = doneNs;
            else if (i == 1) afterRightNs = doneNs;
        }
    }
    const uint64_t waitedNs = uint64_t(rc::NowNs() - waitStartNs);
    d.waitNsTotal += waitedNs;
    if (waitedNs > d.waitNsMax) d.waitNsMax = waitedNs;
    // How much later the right eye lands than the left: the left fence's completion is stamped
    // in the loop, so both fences still pending (the common case) are measured too. Skip
    // timed-out waits so the 50 ms ceiling does not pollute the right-eye tail stat.
    if (m_vrGpuSyncMode == 0 && !timedOut && clampedCount == 2 && pending[1] && afterRightNs >= afterLeftNs) {
        const uint64_t tailNs = uint64_t(afterRightNs - afterLeftNs);
        ++d.skewSamples;
        d.skewNsTotal += tailNs;
        if (tailNs > d.skewNsMax) d.skewNsMax = tailNs;
    }
    if (timedOut) {
        ++d.timedOut;
        glFinish();
    }
    for (int i = 0; i < count; ++i) glDeleteSync(fences[i]);
#endif
}

// No new frame for this display: move the moving things on from the last picture. The layer
// keeps the last frame's pose, so the compositor still turns it with the head.
void App::GenerateFrame(const FrameState& frame) {
    ++m_generationDiag.calls;
    rc::GenerationInput in;
    in.enabled = m_settings.frameGeneration;
    in.vr = m_mode == Mode::Vr;
    in.latched = m_vrLatched;
    in.hasFrame = m_vrHasFrame;
    in.swapchain = VrSwapchainReady();
    in.motionMoves = m_motionMoves;
    in.motionConsistent = m_motionConsistent;
    in.motionFrameNs = m_motionFrameNs;
    in.sinceFrameNs = rc::ElapsedSinceLatchedFrameNs(m_xr.ToMonotonicNs(frame.predictedDisplayTime), m_vrLatchedDisplayNs,
                                                     int64_t(m_vrMeta.trackingTimestampNs));
    in.displayNs = frame.period > 0 ? double(frame.period) : 1e9 / 90.0;
    in.motionIntervalSmoothNs = m_motionIntervalSmoothNs;
    in.upscaled = m_vrUpscaled;
    in.keptReady = m_scene.KeptGenerationReady();
    in.externalReady = m_scene.ExternalGenerationReady();
    const float fieldW = rc::MotionFieldExtent(m_motionWidth, m_motionBlock);
    const float fieldH = rc::MotionFieldExtent(m_motionHeight, m_motionBlock);
    in.fieldWidth = fieldW;
    in.fieldHeight = fieldH;
    // Forced cadence only below ~60 fps at 72 Hz: above that the real frames already cover the
    // display slots, and a forced frame would just take quota from a healthy stream.
    in.force = rc::ShouldForceFrameGeneration(m_motionIntervalSmoothNs, m_motionFrameNs, in.displayNs);
    // Both DrawKeptMoved (un-upscaled m_gsrTexture) and DrawExternalMoved sample the
    // source-resolution VR picture, not the upscaled swapchain target.
    const uint32_t pictureW = m_vrMeta.eyeWidth > 0 ? uint32_t(m_vrMeta.eyeWidth) * 2u
                              : m_vrEyeWidth > 0    ? uint32_t(m_vrEyeWidth) * 2u
                                                    : uint32_t(m_vrSwapchain.width);
    const uint32_t pictureH = m_vrMeta.eyeHeight > 0 ? uint32_t(m_vrMeta.eyeHeight)
                              : m_vrEyeHeight > 0    ? uint32_t(m_vrEyeHeight)
                                                     : uint32_t(m_vrSwapchain.height);
    const float fieldU = rc::MotionFieldUvScale(m_motionWidth, m_motionBlock, pictureW);
    const float fieldV = rc::MotionFieldUvScale(m_motionHeight, m_motionBlock, pictureH);
    const rc::GenerationDecision decision = rc::DecideFrameGeneration(m_genQuota, in);
    if (decision.attempt || decision.quotaBlocked) {
        m_generationDiag.last = decision;
        m_lastGenCap = decision.cap;
    }
    if (decision.attempt) ++m_generationDiag.attempts;
    if (decision.quotaBlocked) ++m_generationDiag.quotaBlocked;
    if (decision.attempt) m_genStats.Attempt();
    if (!decision.draw) {
        // Zero-generation causal sample (fixed size, in place — no per-frame allocation).
        if (m_zeroSampleCount < sizeof(m_zeroSamples) / sizeof(m_zeroSamples[0])) {
            ZeroGenSample& s = m_zeroSamples[m_zeroSampleCount++];
            // Correlate with the PC by trackingTimestampNs, the one value both ends copy
            // verbatim (PC meta.trackingTimestampNs = job.headsetTargetNs).  The wire seq is
            // NOT the PC's producer counter: VideoSender::Send assigns ++m_frameIndex and
            // ignores SendJob::frameIndex, so every stale/oversize drop drifts the two
            // permanently.  Keep the seq for ordering, use ts for cross-end alignment.
            s.frameIndex = m_vrFrameIndex;
            s.trackingTimestampNs = m_vrMeta.trackingTimestampNs;
            s.localSeq = ++m_zeroGenFrameIndex;
            s.reason = uint8_t(decision.reason);
            s.flags = uint8_t((in.motionMoves ? 1 : 0) | (in.motionConsistent ? 2 : 0) |
                              (m_motionMetadataBytes > 0 ? 4 : 0) | (!decision.quotaBlocked ? 8 : 0));
            s.motionBytes = uint16_t(std::min<size_t>(m_motionMetadataBytes, 65535u));
            s.sinceMs = float(in.sinceFrameNs / 1e6);
            s.smoothMs = float(in.motionIntervalSmoothNs / 1e6);
            s.amount = decision.amount;
            s.cap = decision.cap;
        }
        if (decision.attempt && decision.reason == rc::GenerationRejectReason::NoMotion) {
            // m_motionFrameNs stays <= 0 when the packet failed to decode or was legally omitted
            // and, unlike m_motionFailure, survives the 5 s log-window reset.
            if (m_motionFailure == 0 && m_motionMetadataBytes == 0 && m_motionFrameNs <= 0) {
                ++g_noMotionOmittedPacket;
            } else if (m_motionFailure != 0 || m_motionMetadataBytes == 0 || m_motionFrameNs <= 0) {
                ++m_generationDiag.noMotionMissingPacket;
            } else {
                ++m_generationDiag.noMotionStillField;
            }
        }
        m_generationWindow.Record(decision);
        return;
    }
    if (m_vrSplitEyes) {
        GLuint fbos[2] = {0, 0};
        for (int eye = 0; eye < 2; eye++) {
            fbos[eye] = m_xr.AcquireImage(m_vrEyeSwapchains[eye]);
            if (!fbos[eye]) {
                // Uniform hand-back rule for every VR swapchain release, including this partial
                // acquire rollback: submit and wait before the image leaves the app's ownership.
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                glFlush();
                const GLsync partialFence = MakeReleaseFence();
                SyncGpuBeforeRelease(&partialFence, 1);
                for (int prev = 0; prev < eye; prev++) m_xr.ReleaseImage(m_vrEyeSwapchains[prev]);
                ++m_generationDiag.acquireFailed;
                m_vrHasFrame = false;
                m_generationWindow.Record(decision, false);
                return;
            }
        }
        bool drew = true;
        GLsync eyeFence[2] = {nullptr, nullptr};
        for (int eye = 0; eye < 2; eye++) {
            const float u0 = eye * 0.5f, u1 = u0 + 0.5f;
            const int ew = m_vrEyeSwapchains[eye].width, eh = m_vrEyeSwapchains[eye].height;
            bool eyeDrew = false;
            if (decision.path == rc::GenerationPath::Kept) {
                eyeDrew = m_scene.DrawKeptMoved(fbos[eye], ew, eh, decision.scaleX, decision.scaleY, fieldU, fieldV,
                                                u0, 0.f, u1, 1.f);
            } else if (decision.path == rc::GenerationPath::External) {
                eyeDrew = m_scene.DrawExternalMoved(fbos[eye], ew, eh, decision.scaleX, decision.scaleY, fieldU, fieldV,
                                                    u0, 0.f, u1, 1.f);
            }
            drew = drew && eyeDrew;
            eyeFence[eye] = MakeReleaseFence();
        }
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glFlush();
        SyncGpuBeforeRelease(eyeFence, 2);
        bool released = true;
        for (int eye = 0; eye < 2; eye++) {
            released = m_xr.ReleaseImage(m_vrEyeSwapchains[eye]) && released;
        }
        if (!released) ++m_generationDiag.releaseFailed;
        if (!drew) ++m_generationDiag.drawFailed;
        drew = released && drew;
        m_generationWindow.Record(decision, drew);
        if (!drew) {
            m_vrHasFrame = false;
            return;
        }
        m_generatedFrames++;
        m_generatedFramesWindow++;
        ++m_generationDiag.generated;
        if (in.force) ++m_generationDiag.forcedGenerated;
        m_genStats.Generated();
        return;
    }
    const GLuint fbo = m_xr.AcquireImage(m_vrSwapchain);
    if (!fbo) {
        ++m_generationDiag.acquireFailed;
        m_vrHasFrame = false;
        m_generationWindow.Record(decision, false);
        return;
    }
    bool drew = false;
    if (decision.path == rc::GenerationPath::Kept) {
        drew = m_scene.DrawKeptMoved(fbo, m_vrSwapchain.width, m_vrSwapchain.height, decision.scaleX, decision.scaleY, fieldU,
                                     fieldV);
    } else if (decision.path == rc::GenerationPath::External) {
        drew = m_scene.DrawExternalMoved(fbo, m_vrSwapchain.width, m_vrSwapchain.height, decision.scaleX, decision.scaleY, fieldU,
                                         fieldV);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glFlush();  // finish tiling & submit GPU draw before handing swapchain image back
    const GLsync fence = MakeReleaseFence();
    SyncGpuBeforeRelease(&fence, 1);
    const bool released = m_xr.ReleaseImage(m_vrSwapchain);
    if (!released) ++m_generationDiag.releaseFailed;
    if (!drew) ++m_generationDiag.drawFailed;
    drew = released && drew;
    m_generationWindow.Record(decision, drew);
    if (!drew) {
        m_vrHasFrame = false;
        return;
    }
    m_generatedFrames++;
    m_generatedFramesWindow++;
    ++m_generationDiag.generated;
    if (in.force) ++m_generationDiag.forcedGenerated;
    m_genStats.Generated();
}

void App::LatchVideo(const FrameState& frame, bool late) {
    // 1 Hz throttled poll of debug.rincast.* A/B switches (hot-toggleable via adb setprop).
    static int64_t abLastPollNs = 0;
    static float abLateLatchPollMs = 0.f;
    static bool abKeepFrameOnMetaMiss = false;
    if (const int64_t pollNowNs = rc::NowNs(); !abLastPollNs || pollNowNs - abLastPollNs >= 1'000'000'000LL) {
        abLastPollNs = pollNowNs;
        char value[92] = {};
        DebugProperty("debug.rincast.late_latch_poll_ms", value);
        float pollMs = 0.f;
        if (value[0]) {
            char* end = nullptr;
            const float parsed = std::strtof(value, &end);
            while (end && (*end == ' ' || *end == '\t')) ++end;
            if (end && *end == '\0' && std::isfinite(parsed)) pollMs = std::clamp(parsed, 0.f, 4.f);
        }
        if (pollMs != abLateLatchPollMs) {
            abLateLatchPollMs = pollMs;
            RC_LOGI("debug.rincast.late_latch_poll_ms = %.1f: late-latch VR poll budget", pollMs);
        }
        value[0] = 0;
        DebugProperty("debug.rincast.keep_frame_on_meta_miss", value);
        const bool keep = value[0] == '1' && (value[1] == '\0' || value[1] == ' ' || value[1] == '\t');
        if (keep != abKeepFrameOnMetaMiss) {
            abKeepFrameOnMetaMiss = keep;
            RC_LOGI("debug.rincast.keep_frame_on_meta_miss = %d: %s", int(keep),
                    keep ? "retain previous VR frame on metadata miss" : "clear VR frame on metadata miss");
        }
    }

    // Latching waits for swapchain images and blits: keep the network thread out of that.
    // (Only this thread removes decoders, so the last reference still drops on the GL thread.)
    std::vector<std::pair<uint8_t, std::shared_ptr<VideoDecoder>>> decoders;
    std::vector<uint8_t> needKeyframeStreams;
    {
        std::lock_guard lock(m_decoderMutex);
        if (late || m_decoders.size() > 1) decoders.reserve(m_decoders.size());
        for (const auto& [id, dec] : m_decoders) {
            if (dec && !dec->Failed() && dec->NeedsKeyframe()) {
                m_refChainBroken[id] = true;
                needKeyframeStreams.push_back(id);
            }
            // Taken early, a frame would only sit in its layer while the menus are drawn, and one
            // decoded in that time would wait for the next display.
            if (id == rc::kVrStreamId && !late) continue;
            if (dec) decoders.emplace_back(id, dec);
        }
    }
    for (uint8_t id : needKeyframeStreams) {
        if (!IsVisible("monitor-" + std::to_string(id)) && id != rc::kVrStreamId) continue;
        m_client.RequestKeyframe(id);
    }
    bool anyLatched = false;
    for (auto& [id, dec] : decoders) {
        if (!dec) continue;
        // Taken early, a frame would only sit in its layer while the menus are drawn, and one
        // decoded in that time would wait for the next display.
        if (id == rc::kVrStreamId && !late) continue;
        DecodedFrameInfo info;
        bool latched = dec->Latch(info);
        if (!latched && id == rc::kVrStreamId && late && abLateLatchPollMs > 0.f) {
            const int64_t maxBudgetNs = frame.period > 0 ? frame.period / 4 : 4'000'000LL;
            const int64_t pollBudgetNs = std::min<int64_t>(int64_t(abLateLatchPollMs * 1e6f), maxBudgetNs);
            const int64_t deadlineNs = rc::NowNs() + pollBudgetNs;
            while (!latched && rc::NowNs() < deadlineNs) {
                std::this_thread::sleep_for(std::chrono::microseconds(250));
                latched = dec->Latch(info);
            }
        }
        if (!latched) {
            if (id == rc::kVrStreamId) {
                ++m_latchDiag.noImage;
                m_behindSinceNs = 0;  // no picture to take: none waited behind one either
            }
            continue;
        }
        anyLatched = true;
        if (dec->DecodedFrames() >= 60) {
            std::lock_guard lock(m_decoderMutex);
            if (!m_decoderFailStreak.empty()) m_decoderFailStreak.erase(id);
        }
        const int64_t latchNs = rc::NowNs();
        const auto texture = dec->Geometry();
        if (id == rc::kVrStreamId) {
            m_vrMetadataBytes = info.metadata.size();
            const bool haveMeta = info.metadata.size() >= sizeof(rc::VrFrameMetadata);
            const bool haveFoveation = !m_vrFoveated || info.metadata.size() >= sizeof(rc::VrFrameMetadata) + sizeof(rc::VrFoveationMetadata);
            if (!haveMeta || !haveFoveation) {
                ++m_latchDiag.metadataMissing;
                if (abKeepFrameOnMetaMiss) {
                    m_vrLatched = m_motionMoves = m_motionConsistent = false;
                } else {
                    m_vrHasFrame = m_vrLatched = m_motionMoves = m_motionConsistent = false;
                    m_vrLatchNs = m_vrLatchedDisplayNs = 0;
                }
                if (m_settings.frameGeneration) {
                    ++m_motionPackets;
                    ++m_motionPacketFailures;
                    ++m_motionFailureCounts[1];
                    m_motionFailure = 1;
                }
                continue;
            }
            m_vrLatchNs = latchNs;
            rc::VrFrameMetadata nextMeta;
            std::memcpy(&nextMeta, info.metadata.data(), sizeof(nextMeta));
            rc::VrFoveationMetadata nextFoveation{};
            if (m_vrFoveated)
                std::memcpy(&nextFoveation, info.metadata.data() + sizeof(rc::VrFrameMetadata), sizeof(nextFoveation));
#ifndef RINCAST_PICO_LEGACY
            const bool vrNeedsRecreate = m_vrSplitEyes
                ? (m_vrEyeSwapchains[0].needsRecreate || m_vrEyeSwapchains[1].needsRecreate)
                : m_vrSwapchain.needsRecreate;
#else
            const bool vrNeedsRecreate = false;
#endif
            if (!VrSwapchainReady() || vrNeedsRecreate || m_settings.upscaling != m_vrUpscaleSetting) CreateVrSwapchain();
            bool wantKept = false;
            bool keptOk = false;
            if (m_vrSplitEyes) {
                if (!VrSwapchainReady()) {
                    ++m_latchDiag.swapchainMissing;
                    m_vrHasFrame = m_vrLatched = false;
                    m_vrLatchNs = m_vrLatchedDisplayNs = 0;
                    continue;
                }
#ifndef RINCAST_PICO_LEGACY
                // An image left acquired by an earlier latch that bailed between acquire and
                // release can still have draws in flight. It goes back to the compositor under the
                // same discipline as a finished frame below: submit, fence, wait - never a bare
                // release.
                const bool anyStaleEyeAcquired =
                    m_vrEyeSwapchains[0].imageAcquired || m_vrEyeSwapchains[1].imageAcquired;
                if (anyStaleEyeAcquired) {
                    glBindFramebuffer(GL_FRAMEBUFFER, 0);
                    glFlush();
                    const GLsync staleEyeFence = MakeReleaseFence();
                    SyncGpuBeforeRelease(&staleEyeFence, 1);
                    bool relPendingOk = true;
                    for (int eye = 0; eye < 2; eye++) {
                        if (m_vrEyeSwapchains[eye].imageAcquired && !m_xr.ReleaseImage(m_vrEyeSwapchains[eye])) {
                            relPendingOk = false;
                        }
                    }
                    if (!relPendingOk) {
                        ++m_latchDiag.releaseFailed;
                        m_vrHasFrame = m_vrLatched = false;
                        m_vrLatchNs = m_vrLatchedDisplayNs = 0;
                        continue;
                    }
                }
#endif
                GLuint fbos[2] = {0, 0};
                bool acqOk = true;
                for (int eye = 0; eye < 2; eye++) {
                    fbos[eye] = m_xr.AcquireImage(m_vrEyeSwapchains[eye]);
                    if (!fbos[eye]) {
                        // Same uniform rule as every other VR hand-back below.
                        glBindFramebuffer(GL_FRAMEBUFFER, 0);
                        glFlush();
                        const GLsync acquireRollbackFence = MakeReleaseFence();
                        SyncGpuBeforeRelease(&acquireRollbackFence, 1);
                        for (int prev = 0; prev < eye; prev++) m_xr.ReleaseImage(m_vrEyeSwapchains[prev]);
                        acqOk = false;
                        break;
                    }
                }
                if (!acqOk) {
                    ++m_latchDiag.acquireFailed;
                    m_vrHasFrame = m_vrLatched = false;
                    m_vrLatchNs = m_vrLatchedDisplayNs = 0;
                    continue;
                }
                m_vrMeta = nextMeta;
                UpdateVrFoveationFromMeta(nextFoveation.foveaStart);
                const VideoFoveation* foveation = m_vrFoveated ? &m_vrFoveation : nullptr;
                TimeVrDraw(true);
                const float rawSharpen =
                    std::isfinite(m_settings.vrSharpen) ? std::clamp(m_settings.vrSharpen, 0.0f, 1.0f) : 0.0f;
                const float effectiveSharpen = m_vrSharpenBitrateOk ? rawSharpen : 0.0f;
                const float effectiveVibrance =
                    std::isfinite(m_settings.vrVibrance) ? std::clamp(m_settings.vrVibrance, 0.0f, 0.5f) : 0.0f;
                const float effectiveDarkGamma =
                    std::isfinite(m_settings.vrDarkGamma) ? std::clamp(m_settings.vrDarkGamma, 0.0f, 0.35f) : 0.0f;
                m_scene.SetVrImageAdjust(effectiveSharpen, effectiveVibrance, effectiveDarkGamma);
                m_scene.SetFoveaDebug(m_forceFoveaDebug == 1 || (m_forceFoveaDebug == 2 && m_settings.foveaDebug));
                // With the fused single-pass upscaler and the external-moved shader both available,
                // the kept copy is pure overhead: the current frame goes straight from OES to the
                // eye swapchain and generated frames warp the same OES picture.
                wantKept = m_vrUpscaled && (!m_scene.FusedGsrReady() || (m_settings.frameGeneration && !m_scene.ExternalMovedReady()));
                if (wantKept) {
                    keptOk = m_scene.KeepVideo(texture.texture, texture.crop, m_vrEyeWidth * 2, m_vrEyeHeight, foveation,
                                               texture.width, texture.height);
                }
                if (!wantKept || !keptOk) m_scene.ClearKept();
                GLsync eyeFence[2] = {nullptr, nullptr};
                for (int eye = 0; eye < 2; eye++) {
                    const float u0 = eye * 0.5f, u1 = u0 + 0.5f;
                    const int ew = m_vrEyeSwapchains[eye].width, eh = m_vrEyeSwapchains[eye].height;
                    if (m_vrUpscaled) {
                        if (!wantKept && m_scene.FusedGsrReady()) {
                            m_scene.BlitExternalUpscaled(fbos[eye], texture.texture, ew, eh, texture.crop,
                                                         texture.width, texture.height, foveation, u0, 0.f, u1, 1.f);
                        } else if (keptOk) {
                            m_scene.DrawKeptUpscaled(fbos[eye], ew, eh, u0, 0.f, u1, 1.f);
                        } else if (m_scene.FusedGsrReady()) {
                            m_scene.BlitExternalUpscaled(fbos[eye], texture.texture, ew, eh, texture.crop,
                                                         texture.width, texture.height, foveation, u0, 0.f, u1, 1.f);
                        } else {
                            m_scene.BlitExternal(fbos[eye], texture.texture, ew, eh, texture.crop, u0, 0.f, u1, 1.f,
                                                 foveation, effectiveSharpen, effectiveVibrance, effectiveDarkGamma,
                                                 texture.width, texture.height);
                        }
                    } else {
                        m_scene.BlitExternal(fbos[eye], texture.texture, ew, eh, texture.crop, u0, 0.f, u1, 1.f,
                                             foveation, effectiveSharpen, effectiveVibrance, effectiveDarkGamma,
                                             texture.width, texture.height);
                    }
                    eyeFence[eye] = MakeReleaseFence();
                }
                TimeVrDraw(false);
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                glFlush();
                SyncGpuBeforeRelease(eyeFence, 2);
                bool relOk = true;
                for (int eye = 0; eye < 2; eye++) {
                    if (!m_xr.ReleaseImage(m_vrEyeSwapchains[eye])) relOk = false;
                }
                if (!relOk) {
                    ++m_latchDiag.releaseFailed;
                    m_vrHasFrame = m_vrLatched = false;
                    m_vrLatchNs = m_vrLatchedDisplayNs = 0;
                    continue;
                }
            } else {
            if (!m_vrSwapchain.handle) {
                ++m_latchDiag.swapchainMissing;
                m_vrHasFrame = m_vrLatched = false;
                m_vrLatchNs = m_vrLatchedDisplayNs = 0;
                continue;
            }
#ifndef RINCAST_PICO_LEGACY
            // Same rule as the split-eye path above: a swapchain image still held from a latch that
            // bailed before its release is submitted and waited on before it goes back.
            if (m_vrSwapchain.imageAcquired) {
                glBindFramebuffer(GL_FRAMEBUFFER, 0);
                glFlush();
                const GLsync staleSwapchainFence = MakeReleaseFence();
                SyncGpuBeforeRelease(&staleSwapchainFence, 1);
                if (!m_xr.ReleaseImage(m_vrSwapchain)) {
                    ++m_latchDiag.releaseFailed;
                    m_vrHasFrame = m_vrLatched = false;
                    m_vrLatchNs = m_vrLatchedDisplayNs = 0;
                    continue;
                }
            }
#endif
            const GLuint fbo = m_xr.AcquireImage(m_vrSwapchain);
            if (!fbo) {
                ++m_latchDiag.acquireFailed;
                m_vrHasFrame = m_vrLatched = false;
                m_vrLatchNs = m_vrLatchedDisplayNs = 0;
                continue;
            }
            m_vrMeta = nextMeta;
            UpdateVrFoveationFromMeta(nextFoveation.foveaStart);
            const VideoFoveation* foveation = m_vrFoveated ? &m_vrFoveation : nullptr;
            TimeVrDraw(true);
            // GLSL CAS / SGSR1 uSharpen handles continuous 0..1 sharpening on all runtimes
            // (including upscaled GSR and XR_FB_composition_layer_settings) so slider magnitude
            // is never silently dropped.
            const float rawSharpen =
                std::isfinite(m_settings.vrSharpen) ? std::clamp(m_settings.vrSharpen, 0.0f, 1.0f) : 0.0f;
            const float effectiveSharpen = m_vrSharpenBitrateOk ? rawSharpen : 0.0f;
            const float effectiveVibrance =
                std::isfinite(m_settings.vrVibrance) ? std::clamp(m_settings.vrVibrance, 0.0f, 0.5f) : 0.0f;
            const float effectiveDarkGamma =
                std::isfinite(m_settings.vrDarkGamma) ? std::clamp(m_settings.vrDarkGamma, 0.0f, 0.35f) : 0.0f;
            m_scene.SetVrImageAdjust(effectiveSharpen, effectiveVibrance, effectiveDarkGamma);
            m_scene.SetFoveaDebug(m_forceFoveaDebug == 1 || (m_forceFoveaDebug == 2 && m_settings.foveaDebug));
            if (m_vrUpscaled) {
                wantKept = !m_scene.FusedGsrReady() || (m_settings.frameGeneration && !m_scene.ExternalMovedReady());
                if (!wantKept) {
                    m_scene.BlitExternalUpscaled(fbo, texture.texture, m_vrSwapchain.width, m_vrSwapchain.height,
                                                 texture.crop, texture.width, texture.height, foveation);
                } else {
                    keptOk = m_scene.KeepVideo(texture.texture, texture.crop, m_vrEyeWidth * 2, m_vrEyeHeight, foveation,
                                               texture.width, texture.height);
                    if (keptOk) {
                        m_scene.DrawKeptUpscaled(fbo, m_vrSwapchain.width, m_vrSwapchain.height);
                    } else if (m_scene.FusedGsrReady()) {
                        m_scene.BlitExternalUpscaled(fbo, texture.texture, m_vrSwapchain.width, m_vrSwapchain.height,
                                                     texture.crop, texture.width, texture.height, foveation);
                    } else {
                        m_scene.BlitExternal(fbo, texture.texture, m_vrSwapchain.width, m_vrSwapchain.height,
                                             texture.crop, 0, 0, 1, 1, foveation, effectiveSharpen,
                                             effectiveVibrance, effectiveDarkGamma, texture.width, texture.height);
                    }
                }
            } else {
                m_scene.BlitExternal(fbo, texture.texture, m_vrSwapchain.width, m_vrSwapchain.height, texture.crop, 0, 0,
                                     1, 1, foveation, effectiveSharpen, effectiveVibrance, effectiveDarkGamma,
                                     texture.width, texture.height);
            }
            if (!wantKept || !keptOk) m_scene.ClearKept();
            TimeVrDraw(false);
            // Unbind the VR swapchain FBO and flush the GPU draw before releasing ownership
            // to the OpenXR compositor so tiled GPUs (Adreno) cannot race on top/edge tiles.
            glBindFramebuffer(GL_FRAMEBUFFER, 0);
            glFlush();
            const GLsync fence = MakeReleaseFence();
            SyncGpuBeforeRelease(&fence, 1);
            if (!m_xr.ReleaseImage(m_vrSwapchain)) {
                ++m_latchDiag.releaseFailed;
                m_vrHasFrame = m_vrLatched = false;
                m_vrLatchNs = m_vrLatchedDisplayNs = 0;
                continue;
            }
            }
            if ((!wantKept || !keptOk) && m_settings.frameGeneration) {
                const VideoFoveation* foveation = m_vrFoveated ? &m_vrFoveation : nullptr;
                m_scene.RememberExternal(texture.texture, texture.width, texture.height, texture.crop, foveation);
            } else if (!m_settings.frameGeneration || (wantKept && keptOk)) {
                m_scene.ClearExternal();
            }
            const int64_t displayNs = m_xr.ToMonotonicNs(frame.predictedDisplayTime);
            const bool discontinuous = (m_vrFrameIndex != 0 && info.frameIndex != m_vrFrameIndex + 1);
            m_vrHasFrame = true;
            m_vrLatched = true;
            m_vrFrameIndex = info.frameIndex;
            m_vrLatchedDisplayNs = displayNs;
            // Each decoded frame owns a fresh budget for the empty display slots that follow it.
            // A sudden drop from 72 to 30 fps must land on the wide budget immediately: the 0.8/0.2
            // EMA would otherwise keep the old, short interval for another 4-5 frames and starve
            // exactly the slots this change exists to fill.
            ReadMotion(info.metadata);
            if (discontinuous) {
                // Never extrapolate across a missing-frame / recovery gap.
                m_motionConsistent = false;
                m_motionMoves = false;
                m_genQuota.Arm(false, 0);
            } else {
                const double slotIntervalNs =
                    std::max(m_motionIntervalSmoothNs, double(m_motionFrameNs > 0 ? m_motionFrameNs : 0));
                const int generationSlots = rc::FrameGenerationSlots(slotIntervalNs, double(frame.period));
                m_genQuota.Arm(m_settings.frameGeneration, generationSlots);
                if (m_settings.frameGeneration && !m_genQuotaAnnounced) {
                    m_genQuotaAnnounced = true;
                    RC_LOGI("Frame generation quota armed: %d slots per decoded frame", generationSlots);
                }
            }
            m_vrFrames++;
            // ROUND20 T4: the decoded-frame seq range this diag window covers (telemetry
            // only; the PC logs its producer's own seq so logpair can pair the ends).
            if (!m_seqWindowMin) m_seqWindowMin = m_vrFrames;
            m_seqWindowMax = m_vrFrames;
            // Latency feedback: the frame was rendered for `trackingTimestampNs` and will be
            // shown at this frame's display time; steer our prediction toward reality.
            const double errorMs = double(displayNs - int64_t(m_vrMeta.trackingTimestampNs)) / 1e6;
            if (std::fabs(errorMs) < 200) m_pipelineLatencyMs = std::clamp(m_pipelineLatencyMs + errorMs * 0.05, 15.0, 120.0);
            m_audio.SetVideoPipelineLatencyMs(float(m_pipelineLatencyMs));  // A/V soft-sync hint (ignored unless enabled)
            int64_t sampledNs = 0;
            {
                std::lock_guard lock(m_trackingSentMutex);
                auto it = m_trackingSent.find(m_vrMeta.trackingTimestampNs);
                if (it != m_trackingSent.end()) sampledNs = it->second;
            }
            // A22 (TASK-LATENCY-EMA): the panels' EMA takes at most one latency sample per
            // display frame. Pose age comes first (what VD's overlay shows); a desktop latch's
            // transport age only fills the slot when no pose age landed this frame, and frames
            // with neither leave the EMA alone. The 1 s window sums below stay raw.
            if (sampledNs) m_frameLatencyMs = double(displayNs - sampledNs) / 1e6;
            // TASK-LATENCY-METER-FIX-2026-11-22 §1.1: the total and the stages count the
            // same frames under the same conditions, so the stages add up to the total
            // instead of falling short of it. Frames before the clocks are matched are
            // left out of both (the first seconds of a session only).
            if (sampledNs && haveMeta && info.receivedNs && info.decodedNs && m_client.HasClockOffset()) {
                // PC times onto the headset's clock. How the pose's trip to the PC and the
                // game share the time between them isn't measured: the trip counts as half
                // the round trip.
                m_latencySum += double(displayNs - sampledNs) / 1e6;
                m_latencyCount++;
                const int64_t offset = m_client.ClockOffsetNs();
                const double up = m_client.Stats().rttMs / 2;
                double s[kStageCount] = {-1, -1, -1, -1, -1, -1, -1, -1, -1};
                s[kStageUplink] = up;
                s[kStageGame] = double(m_vrMeta.pcSubmitNs - offset - sampledNs) / 1e6 - up;
                s[kStageEncoderWait] = double(m_vrMeta.pcEncodeStartNs - m_vrMeta.pcSubmitNs) / 1e6;
                s[kStageEncode] = double(m_vrMeta.pcEncodeEndNs - m_vrMeta.pcEncodeStartNs) / 1e6;
                s[kStageDownlink] = double(info.receivedNs - (m_vrMeta.pcEncodeEndNs - offset)) / 1e6;
                s[kStageDecode] = double(info.decodedNs - info.receivedNs) / 1e6;
                s[kStageNextFrame] = double(latchNs - info.decodedNs) / 1e6;
                s[kStageCompositor] = double(displayNs - latchNs) / 1e6;
                AddStages(s);
            }
            // Where this frame landed against the moment it should have been ready: the late
            // latch, less a margin. Folded into one display period, since a frame that just
            // missed it is the same story as one a whole period too early. Not while the PC
            // moves its frames to let waiting pictures run out: they land all over the period.
            if (m_latchLeadNs > 0 && info.decodedNs && frame.period > 0 && latchNs >= m_slipUntilNs) {
                const double period = double(frame.period);
                const double target = double(displayNs) - m_latchLeadNs - m_phaseMarginNs;
                double e = std::fmod(double(info.decodedNs) - target, period);
                if (e >= period / 2) e -= period;
                if (e < -period / 2) e += period;
                m_phaseErrors.push_back(e);
                if (e > m_phaseMarginNs) {
                    m_flowLate++;
                    m_diagFlowLate++;
                }
                // For the log, folded the way SteerVrTiming folds lateness (frames run late far
                // more than early): up to 80% of a period late, up to 20% early.
                const double late = std::fmod(e + 1.2 * period, period) - 0.2 * period;
                m_flowSlackMs.push_back(float((m_phaseMarginNs - late) / 1e6));
            }
            CatchUpVr(*dec, info.waiting, frame);
        } else {
            Window* w = m_windows.Find("monitor-" + std::to_string(id));
            if (!w) continue;
            w->videoTexture = texture.texture;
            std::memcpy(w->videoCrop, texture.crop, sizeof(w->videoCrop));
            if (w->layerBacked) {
                auto& sc = m_monitorLayers[id];
                if (sc.handle && (sc.width != dec->Width() || sc.height != dec->Height() || sc.needsRecreate)) {
                    const bool destroyed = m_xr.DestroySwapchain(sc);
                    m_monitorFresh.erase(id);
                    w->videoReady = false;
                    if (!destroyed) continue;
                }
                if (!sc.handle)
                    m_xr.CreateSwapchain(dec->Width(), dec->Height(), GL_SRGB8_ALPHA8, 1, false, sc, 1,
                                         ("monitor-" + std::to_string(id)).c_str());
                if (sc.handle) {
                    const GLuint fbo = m_xr.AcquireImage(sc);
                    if (fbo) {
                        m_scene.BlitExternalMono(fbo, texture.texture, sc.width, sc.height, texture.crop, texture.width, texture.height);
                        glBindFramebuffer(GL_FRAMEBUFFER, 0);
                        glFlush();
                        if (m_xr.ReleaseImage(sc)) {
                            m_monitorFresh[id] = true;
                            w->videoReady = true;
                        } else {
                            // Never leave a submitted layer pointing at an acquired image: force the
                            // next frame through swapchain recreation so the stale acquire is reclaimed.
                            m_monitorFresh.erase(id);
                            w->videoReady = false;
                            sc.needsRecreate = true;
                        }
                    }
                }
            } else {
                w->videoReady = true;
            }
            if (info.receivedNs) {
                const int64_t displayNs = m_xr.ToMonotonicNs(frame.predictedDisplayTime);
                rc::DesktopFrameMetadata dm{};
                if (info.metadata.size() >= sizeof(dm) && info.decodedNs && m_client.HasClockOffset()) {
                    // From the PC's capture to the headset's display, as the protocol defines it.
                    std::memcpy(&dm, info.metadata.data(), sizeof(dm));
                    const int64_t offset = m_client.ClockOffsetNs();
                    const double transportMs = double(displayNs - (dm.pcCaptureNs - offset)) / 1e6;
                    m_latencySum += transportMs;
                    // A22 (TASK-LATENCY-EMA): transport age only fills the EMA's slot when no
                    // pose age landed this display frame (the VR latch's pose age wins).
                    if (m_frameLatencyMs < 0) m_frameLatencyMs = transportMs;
                    double s[kStageCount] = {-1, -1, -1, -1, -1, -1, -1, -1, -1};
                    s[kStageCapture] = double(dm.pcEncodeEndNs - dm.pcCaptureNs) / 1e6;
                    s[kStageDownlink] = double(info.receivedNs - (dm.pcEncodeEndNs - offset)) / 1e6;
                    s[kStageDecode] = double(info.decodedNs - info.receivedNs) / 1e6;
                    s[kStageNextFrame] = double(latchNs - info.decodedNs) / 1e6;
                    s[kStageCompositor] = double(displayNs - latchNs) / 1e6;
                    AddStages(s);
                } else {
                    // Before the clocks are matched: the headset's part only.
                    m_latencySum += double(displayNs - info.receivedNs) / 1e6;
                }
                m_latencyCount++;
            }
        }
        m_genStats.source += id == rc::kVrStreamId || m_mode != Mode::Vr ? 1 : 0;
    }
    if (anyLatched) glBindFramebuffer(GL_FRAMEBUFFER, 0);

    // A22 (TASK-LATENCY-EMA): commit the display frame's one staged latency sample to the
    // panels' EMA - the same lerp VD's overlay uses (PerformanceOverlay.cs:386: alpha 0.02,
    // a ~50-frame time constant), so spikes smooth into the trend. No 0.999 s cap: that cap
    // is an artifact of VD's seconds-normalized VRLatency, ours is plain milliseconds. VD
    // also floors its total at the runtime's motion-to-photon minimum, which OpenXR gives us
    // no equivalent API to query - and the pose age already contains the trip to the PC, so
    // that floor is not reproduced. Only the late latch commits: both latches of a display
    // frame stage into the same slot, so the EMA still moves at most once per display frame.
    if (late && m_frameLatencyMs >= 0) {
        m_latencyEma = m_latencyEma < 0 ? m_frameLatencyMs : m_latencyEma + 0.02 * (m_frameLatencyMs - m_latencyEma);
        m_frameLatencyMs = -1;
    }

    // Once per second: statistics for the overlay and the PC (late latch only so 1 Hz work
    // never runs ahead of RenderEyes or delays the late latch).
    const int64_t now = rc::NowNs();
    if (late && now - m_statsWindowStart > 1'000'000'000LL) {
        const double secs = double(now - m_statsWindowStart) / 1e9;
        m_statsWindowStart = now;
#ifndef NDEBUG  // probes are dev tools; release builds skip the files/ polling entirely
        // ROUND19 E1 probe: the displayTime delta switch, polled here once a second (no per-frame
        // IO). Missing, empty or unparsable file reads as 0, i.e. the untouched behavior.
        {
            int probeDelta = 0;
            std::FILE* f = std::fopen((Platform::FilesDir() + "/display_delta.txt").c_str(), "rb");
            if (f) {
                char buf[32] = {};
                const size_t got = std::fread(buf, 1, sizeof(buf) - 1, f);
                std::fclose(f);
                char* end = nullptr;
                const long parsed = std::strtol(buf, &end, 10);
                if (got && end != buf) probeDelta = int(std::clamp(parsed, -3L, 0L));
            }
            if (probeDelta != m_displayDeltaFile) {
                m_displayDeltaFile = probeDelta;
                RC_LOGI("DisplayTime probe: delta=%d frames", probeDelta);
            }
        }
        // ROUND20 L17: the diagnostics switch panel - four files/ switches polled once a
        // second (no per-frame IO), logged only on change, effects applied here. The
        // foveation/scale overrides ride the next settings push; the forced refresh rate
        // is re-asserted every second because KeepRefreshRate re-asks for the setting's
        // own rate every two.
        {
            auto readSwitch = [](const char* name) -> long {
                std::FILE* f = std::fopen((Platform::FilesDir() + ("/" + std::string(name))).c_str(), "rb");
                if (!f) return -1;  // missing file: caller decides the default
                char buf[32] = {};
                const size_t got = std::fread(buf, 1, sizeof(buf) - 1, f);
                std::fclose(f);
                char* end = nullptr;
                const long parsed = std::strtol(buf, &end, 10);
                return (got && end != buf) ? parsed : -1;
            };
            {
                const long parsed = readSwitch("force_encode_scale.txt");
                const int v = (parsed >= 50 && parsed <= 100) ? int(parsed) : 0;
                if (v != m_forceEncodeScale) {
                    m_forceEncodeScale = v;
                    RC_LOGI("Debug force_encode_scale: %d (0 off, else the encode scale percent)", v);
                    m_client.SendControl(SettingsUpdateForPc());
                }
            }
            {
                const long parsed = readSwitch("force_foveation.txt");
                const int v = (parsed == 0 || parsed == 1) ? int(parsed) : 2;
                if (v != m_forceFoveation) {
                    m_forceFoveation = v;
                    RC_LOGI("Debug force_foveation: %d (0 off, 1 on, 2 follow settings)", v);
                    m_client.SendControl(SettingsUpdateForPc());
                }
            }
            {
                const long parsed = readSwitch("force_fovea_debug.txt");
                const int v = (parsed == 0 || parsed == 1) ? int(parsed) : 2;
                if (v != m_forceFoveaDebug) {
                    m_forceFoveaDebug = v;
                    RC_LOGI("Debug force_fovea_debug: %d (0 off, 1 on, 2 follow settings)", v);
                }
            }
            {
                const long parsed = readSwitch("force_refresh.txt");
                const int v = (parsed == 72 || parsed == 90) ? int(parsed) : 0;
                if (v != m_forceRefresh) {
                    m_forceRefresh = v;
                    RC_LOGI("Debug force_refresh: %d (0 off, else forced Hz)", v);
                    m_xr.SetRefreshRate(v ? float(v) : m_settings.refreshRate);
                } else if (v) {
                    m_xr.SetRefreshRate(float(v));  // keep winning over KeepRefreshRate
                }
            }
            {
                const long parsed = readSwitch("decode_stats.txt");
                const bool v = parsed == 1;
                if (v != m_decodeQuantiles) {
                    m_decodeQuantiles = v;
                    m_client.SetDecodeQuantiles(v);
                    RC_LOGI("Debug decode_stats: %d (decode p50/p95 in the diag line)", v ? 1 : 0);
                }
            }
        }
#endif  // NDEBUG probes
        const bool vr = m_mode == Mode::Vr || m_mode == Mode::LaunchingVr;
        m_stats.fps = m_genStats.source / secs / std::max<size_t>(1, vr ? 1 : m_desktopStreams.size());
        m_stats.generatedFps = m_genStats.GeneratedFps(secs);
        m_stats.generatedRejectedFps = m_genStats.RejectedFps(secs);
        // VD-OBSERVE (TASK 2026-11-20 §2.1): the pace policy, ticked at 1 Hz here rather than in
        // GenerateFrame(): that one only runs with frame generation on, which is off by default,
        // so its log would never be seen - exactly the state we want to judge first.
        // Observation only: nothing below changes drawing, decoding or requests.
        // recvFps (m_stats.fps) is the count of decoded frames newly latched per second -
        // generated frames do NOT count in it (they go to m_generatedFrames, see :2023/:2157).
        if (vr && m_xr.RefreshRate() > 0) {
            rc::LinkPolicyInput policyIn;
            policyIn.targetFps = m_xr.RefreshRate();
            const auto vrStatsIt = m_serverStats.find("vr");
            policyIn.gameFps = vrStatsIt != m_serverStats.end() ? float(JsonDouble(*vrStatsIt, "gameFps", 0.0)) : 0.f;
            policyIn.recvFps = float(m_stats.fps);
            policyIn.aer = false;  // reserved: no AER source on this build
            const rc::PaceMode pace = rc::UpdateLinkPolicy(m_linkPolicy, policyIn, now);
            if (++m_linkPolicyTicks % 5 == 0) {
                double encFps = 0, dropped = 0;
                if (vrStatsIt != m_serverStats.end()) {
                    encFps = JsonDouble(*vrStatsIt, "encFps", 0.0);
                    dropped = JsonDouble(*vrStatsIt, "droppedFps", 0.0);
                }
                RC_LOGD("Link policy: %s (%s), game %.0f/%.1f fps (raw/smoothed), shown %.1f, target %.0f Hz, "
                        "enc %.0f fps, dropped %.0f/s",
                        rc::PaceModeName(pace), rc::PaceReasonName(m_linkPolicy.lastReason),
                        policyIn.gameFps, m_linkPolicy.smoothedGameFps, m_stats.fps, policyIn.targetFps,
                        encFps, dropped);
            }
        }
        m_stats.latencyMs = m_latencyCount ? m_latencySum / m_latencyCount : 0;
        m_genStats.Reset();
        m_latencySum = 0;
        m_latencyCount = 0;
        json stages = json::object();
        for (int i = 0; i < kStageCount; i++) {
            m_stats.stageMs[i] = m_stageFrames[i] ? m_stageSum[i] / m_stageFrames[i] : -1;
            if (m_stats.stageMs[i] >= 0) stages[kLatencyStages[i].key] = std::round(m_stats.stageMs[i] * 10) / 10;
            m_stageSum[i] = 0;
            m_stageFrames[i] = 0;
        }
        // ROUND18 L8-TELEM: the window's average submit->lit, -1 when no frame was measured.
        const double submitLitMs = m_submitLitFrames ? m_submitLitSumMs / m_submitLitFrames : -1.0;
        m_submitLitSumMs = 0;
        m_submitLitFrames = 0;
        m_stats.rttMs = m_client.Stats().rttMs;
        double decode = -1.0;
        double decodeExcl = -1.0;
        bool hasActiveDecoder = false;
        for (auto& [id, dec] : decoders) {
            if (!dec) continue;
            const double d = dec->AverageDecodeMs();
            const double dExcl = dec->AverageExclusiveDecodeMs();
            const double slowest = dec->TakeMaxDecodeMs();
            if (id == rc::kVrStreamId) m_flowDecodeMaxMs = std::max(m_flowDecodeMaxMs, slowest);
            if ((id == rc::kVrStreamId) == vr) {
                hasActiveDecoder = hasActiveDecoder || dec->Started();
                // Keep UDP VideoFeedbackPayload::decodeMs >= 0 for backward compatibility.
                m_client.ReportDecode(id, d >= 0.0 ? d : 0.0, m_stats.latencyMs);
                if (d >= 0.0) decode = std::max(decode, d);
                if (dExcl >= 0.0) decodeExcl = std::max(decodeExcl, dExcl);
            }
        }
        m_stats.decodeMs = decode;
        uint32_t dropsTotal = 0;
        {
            std::lock_guard lock(m_decoderMutex);
            dropsTotal = m_queueDrops;
        }
        const uint32_t dropsDelta = dropsTotal >= m_queueDropsPrev ? dropsTotal - m_queueDropsPrev : dropsTotal;
        m_queueDropsPrev = dropsTotal;
        const bool decodeStalled = hasActiveDecoder && decode < 0.0;
        const float decP50_1s = m_decSamples1s.Percentile(50.f);
        const float decP95_1s = m_decSamples1s.Percentile(95.f);
        m_decSamples1s.Reset();
        // ROUND18 L5: stale decoded frames dropped in this 1 s window (output-side
        // protection, see VideoDecoder::HandOver / Latch). Counter is cumulative,
        // so report the delta; a decoder swap resets it, so take skippedNow directly.
        {
            uint32_t skippedNow = 0;
            for (auto& [id, dec] : decoders)
                if (dec && (id == rc::kVrStreamId) == vr) skippedNow += dec->SkippedFrames();
            m_statsDropStale = skippedNow >= m_statsSkippedPrev ? skippedNow - m_statsSkippedPrev : skippedNow;
            m_statsSkippedPrev = skippedNow;
        }
        if (const auto vrIt = vr ? m_serverStats.find("vr") : m_serverStats.end(); vrIt != m_serverStats.end()) {
            m_stats.mbps = JsonDouble(*vrIt, "mbps", 0.0);
            const double targetKbps = JsonDouble(*vrIt, "bitrateKbps", 0.0);
            m_stats.targetKbps = targetKbps;
            m_stats.pcEncodeMs = JsonDouble(*vrIt, "encodeMs", 0.0);
            m_stats.pcFramesLost = (*vrIt).value("framesLost", 0);
            m_vrTargetMbps = (std::isfinite(targetKbps) && targetKbps > 0.0) ? (targetKbps / 1000.0) : 0.0;
            // Gate sharpening on allocated target bitrate (not wire bytes, which drop below 35 Mbps
            // on simple scenes at QP floor and caused 299 ON/OFF snaps) with 30/38 Mbps hysteresis.
            if (m_vrTargetMbps <= 0.0 || m_vrTargetMbps >= 38.0) {
                m_vrSharpenBitrateOk = true;
            } else if (m_vrTargetMbps < 30.0) {
                m_vrSharpenBitrateOk = false;
            }
        } else if (const auto deskIt = m_serverStats.find("desktop"); deskIt != m_serverStats.end()) {
            double mbps = 0, target = 0, encode = 0;
            int lost = 0;
            if (deskIt->is_array()) {
                for (const auto& d : *deskIt) {
                    mbps += JsonDouble(d, "mbps", 0.0);
                    target += JsonDouble(d, "bitrateKbps", 0.0);
                    encode = std::max(encode, JsonDouble(d, "encodeMs", 0.0));
                    lost += d.value("framesLost", 0);
                }
            }
            m_stats.mbps = mbps;
            m_stats.targetKbps = target;
            m_stats.pcEncodeMs = encode;
            m_stats.pcFramesLost = lost;
            m_vrTargetMbps = 0.0;
            m_vrSharpenBitrateOk = true;
        } else {
            m_vrTargetMbps = 0.0;
            m_vrSharpenBitrateOk = true;
            m_stats.targetKbps = m_stats.pcEncodeMs = 0;
            m_stats.pcFramesLost = 0;
        }
        const char* names[] = {"H.264", "HEVC", "AV1"};
        m_stats.codec = vr ? names[int(m_vrCodec) % 3]
                           : (m_desktopStreams.empty() ? "" : names[int(m_desktopStreams.begin()->second.codec) % 3]);
        m_stats.width = vr ? m_vrEyeWidth : (m_desktopStreams.empty() ? 0 : m_desktopStreams.begin()->second.width);
        m_stats.height = vr ? m_vrEyeHeight : (m_desktopStreams.empty() ? 0 : m_desktopStreams.begin()->second.height);

        // Diagnostics only: the headset's display side on a one-second clock, so the
        // "rc vr rx 1s" receive line and this line can be read against the PC's
        // "rc diag 1s" at the same second. All values are computed above for the overlay.
        if (vr) {
            char seqPart[32];
            if (m_seqWindowMin) snprintf(seqPart, sizeof(seqPart), ", seq %u-%u", m_seqWindowMin, m_seqWindowMax);
            else snprintf(seqPart, sizeof(seqPart), ", seq -");
            // TASK-DEC-PERCENTILE-2026-11-20 §1.3.3: the quantiles come from the app's own
            // per-frame sampler now, so the field carries data without the debug switch.
            // Format string untouched.
            // 1 Hz volume: Debug under the PC log policy ("log.control"); it still
            // reaches the file at the default full level. Format string untouched.
            RC_LOGD("rc vr diag 1s: %d shown, %d repeated, %d late of %d displays (flow window), %d generated, "
                    "%u stale dropped; "
                    "latency %.1f ms, pipeline %.1f ms, decode %.1f ms, rtt %.1f ms, stages %s, submit->lit %.1f ms, "
                    "dt-probe %d%s, fes %d, ffov %d, fref %d, dec p50/p95 %.1f/%.1f",
                    m_diagFlowShown,
                    std::max(0, m_diagFlowDisplays - m_diagFlowShown - int(m_generatedFramesWindow)),
                    m_diagFlowLate, m_diagFlowDisplays, m_generatedFramesWindow,
                    m_statsDropStale,
                    m_stats.latencyMs, m_pipelineLatencyMs, m_stats.decodeMs, m_stats.rttMs,
                    stages.empty() ? "NA" : stages.dump().c_str(), submitLitMs, m_displayDeltaApplied, seqPart,
                    m_forceEncodeScale, m_forceFoveation, m_forceRefresh, m_decSamples.Percentile(50.f),
                    m_decSamples.Percentile(95.f));
            m_diagFlowDisplays = m_diagFlowShown = m_diagFlowLate = 0;
            m_generatedFramesWindow = 0;
            // TASK-DEC-PERCENTILE-2026-11-20 §1.3.4: the APK-forensics grep anchor and device
            // cross-check line - the same decode_stats switch as the panel above gates it, so
            // the default log volume is unchanged.
            if (m_decodeQuantiles)
                RC_LOGI("decode p50=%.1f p95=%.1f (n=%d)", m_decSamples.Percentile(50.f),
                        m_decSamples.Percentile(95.f), m_decSamples.Count());
            m_seqWindowMin = 0;
            m_seqWindowMax = 0;
            // TASK-A80 M2: the runtime's measured view fov (XrContext::BeginFrame ->
            // frame.eyes[e].fov) next to the fovTan the PC told us to declare
            // (m_vrMeta.fovTan, what BuildLayers turns into m_vrViews[e].fov), index by
            // index, on the existing 1 s diag beat - no new timer. Readings only: neither
            // array is touched here, and the layer is built elsewhere.
            // Both sides print as POSITIVE magnitudes in vr_bridge.h's order
            // (left, right, up, down), so a match is a plain number-for-number read.
            // It settles the card's Q1: if the runtime's angleUp lines up with meta[3]
            // rather than meta[2], the contract is inverted and the evidence is on the
            // device instead of in a reading of the code. Q2 rides along: the printed
            // degrees show whether either side is stuck on whole numbers.
            {
                static const char* const kIdxName[4] = {"left", "right", "up", "down"};
                const double kRad = 180.0 / 3.14159265358979323846;
                double rtAll[2][4] = {};
                float metaAll[2][4] = {};
                bool fovChanged = !m_fovCmpValid;
                for (int eye = 0; eye < 2; eye++) {
                    const float* t = m_vrMeta.fovTan[eye];
                    const XrFovf& f = frame.eyes[eye].fov;
                    // XrFovf carries the sign the projection needs; the metadata is
                    // unsigned tangents, so compare magnitudes in degrees.
                    const double rt[4] = {std::fabs(double(f.angleLeft)) * kRad, std::fabs(double(f.angleRight)) * kRad,
                                          std::fabs(double(f.angleUp)) * kRad, std::fabs(double(f.angleDown)) * kRad};
                    for (int k = 0; k < 4; k++) {
                        rtAll[eye][k] = rt[k];
                        metaAll[eye][k] = t[k];
                        if (std::fabs(rtAll[eye][k] - m_fovCmpPrevRt[eye][k]) > 1e-4 ||
                            std::fabs(metaAll[eye][k] - m_fovCmpPrevMeta[eye][k]) > 1e-5f) {
                            fovChanged = true;
                        }
                    }
                }
                const int64_t fovNowNs = rc::NowNs();
                if (fovChanged || (fovNowNs - m_fovCmpLastLogNs) >= 60'000'000'000LL) {
                    m_fovCmpValid = true;
                    m_fovCmpLastLogNs = fovNowNs;
                    char cmp[1000];
                    int used = snprintf(cmp, sizeof(cmp), "rc fov cmp 1s:");
                    for (int eye = 0; eye < 2; eye++) {
                        if (used <= 0 || used >= int(sizeof(cmp))) break;
                        const float* t = metaAll[eye];
                        const XrFovf& f = frame.eyes[eye].fov;
                        const double* rt = rtAll[eye];
                        const double md[4] = {std::atan(double(t[0])) * kRad, std::atan(double(t[1])) * kRad,
                                              std::atan(double(t[2])) * kRad, std::atan(double(t[3])) * kRad};
                        int worst = 0;
                        for (int k = 1; k < 4; k++) {
                            m_fovCmpPrevRt[eye][k] = rt[k];
                            m_fovCmpPrevMeta[eye][k] = t[k];
                            if (std::fabs(rt[k] - md[k]) > std::fabs(rt[worst] - md[worst])) worst = k;
                        }
                        m_fovCmpPrevRt[eye][0] = rt[0];
                        m_fovCmpPrevMeta[eye][0] = t[0];
                        const int n = snprintf(
                            cmp + used, sizeof(cmp) - used,
                            " e%d rtDeg %.9g %.9g %.9g %.9g (rad %.9g %.9g %.9g %.9g) metaTan %.9g %.9g %.9g %.9g"
                            " metaDeg %.9g %.9g %.9g %.9g maxdev %s %.9g deg;",
                            eye, rt[0], rt[1], rt[2], rt[3], double(f.angleLeft), double(f.angleRight),
                            double(f.angleUp), double(f.angleDown), t[0], t[1], t[2], t[3], md[0], md[1], md[2], md[3],
                            kIdxName[worst], rt[worst] - md[worst]);
                        if (n > 0) used += n;
                    }
                    // Log audit P1-1: Debug, not Info. This is a 1 Hz field-by-field comparison
                    // of the runtime's FOV against the metadata's, i.e. a diagnostic trace with no
                    // user-visible event behind it, and at level 1 (standard) it is the single
                    // largest contributor to the log file. It still reaches the file at level 2
                    // (full) and is dropped at 0 and 1, which is what the PC's three-position
                    // switch is for. The 1 Hz diag line it rides in with ("rc vr diag 1s:") is
                    // already RC_LOGD for the same reason - both sit inside the same once-per-second
                    // `if (late && now - m_statsWindowStart > 1'000'000'000LL)` block, that one
                    // roughly a hundred lines earlier in it, so "the line immediately above" was
                    // never where it was. What does sit between the two is the APK-forensics
                    // "decode p50=" line, and it is still RC_LOGI on purpose: it is additionally
                    // gated on the m_decodeQuantiles debug switch rather than firing on every beat,
                    // so it is off by default and is not part of the standing log volume this
                    // demotion is about. (This line's own emission is likewise throttled inside the
                    // beat - the `fovChanged || ... >= 60'000'000'000LL` test above - but the
                    // comparison itself is rebuilt every second, which is what "1 Hz" refers to.)
                    RC_LOGD("%s", cmp);
                }
            }
        }
        m_client.SendControl({{"type", rc::msg::kStats},
                              {"stats", {{"fps", m_stats.fps}, {"latencyMs", m_stats.latencyMs}, {"decodeMs", m_stats.decodeMs},
                                         {"decodeExclMs", decodeExcl}, {"decodeP50Ms", decP50_1s}, {"decodeP95Ms", decP95_1s},
                                         {"decodeStalled", decodeStalled}, {"queueDrops", dropsDelta}, {"queueDropsTotal", dropsTotal},
                                         {"latencyStages", stages},
                                         {"debugFes", m_forceEncodeScale}, {"debugFfov", m_forceFoveation}, {"debugFref", m_forceRefresh},
                                         {"debugDec", m_decodeQuantiles ? 1 : 0}}}});
    }
}

// Recomputes inverse foveation density from the actual SteamVR render eye size in
// m_vrMeta (matching PC Foveator::Squeeze bit-for-bit) so non-100% SteamVR resolution
// overrides never mismatch the foveation box density on the headset.
void App::UpdateVrFoveationFromMeta(const float foveaStart[2][2]) {
    if (!m_vrFoveated) return;
    const float F = m_vrFoveation.size;
    const float oneMinusF = std::max(1e-4f, 1.0f - F);
    const uint32_t eyeW = m_vrMeta.eyeWidth > 0 ? m_vrMeta.eyeWidth : uint32_t(std::max(0, m_vrEyeWidth));
    const uint32_t eyeH = m_vrMeta.eyeHeight > 0 ? m_vrMeta.eyeHeight : uint32_t(std::max(0, m_vrEyeHeight));
    const uint32_t cw = m_vrCodedEyeWidth > 0 ? uint32_t(m_vrCodedEyeWidth) : eyeW;
    const uint32_t ch = m_vrCodedEyeHeight > 0 ? uint32_t(m_vrCodedEyeHeight) : eyeH;
    m_vrFoveation.density[0] = std::clamp(eyeW ? (float(cw) / eyeW - F) / oneMinusF : 1.0f, 1e-3f, 1.0f);
    m_vrFoveation.density[1] = std::clamp(eyeH ? (float(ch) / eyeH - F) / oneMinusF : 1.0f, 1e-3f, 1.0f);
    const float maxStart = std::max(0.0f, 1.0f - F);
    for (int eye = 0; eye < 2; eye++) {
        for (int axis = 0; axis < 2; axis++) {
            const float v = foveaStart[eye][axis];
            m_vrFoveation.start[eye][axis] = std::isfinite(v) ? std::clamp(v, 0.0f, maxStart) : maxStart * 0.5f;
        }
    }
}

// The PC paces SteamVR with a vsync of its own, at the headset's rate but not in step with
// its display: frames finished at any point of the headset's frame and waited up to a whole
// one to be shown. Twice a second, tell the PC how far to move its vsync so they finish just
// before the late latch, with a margin wide enough for how much they vary.
void App::SteerVrTiming(const FrameState& frame) {
    const int64_t now = rc::NowNs();
    if (m_mode != Mode::Vr || frame.period <= 0) {
        m_phaseErrors.clear();
        m_arrivalSpread.clear();
        m_queueWanted = 1;
        m_phaseSentNs = now;
        return;
    }
    // While the PC moves its frames later (CatchUpVr), there is nothing to steer by.
    if (now < m_slipUntilNs) {
        m_phaseErrors.clear();
        m_phaseSentNs = now;
        return;
    }
    if (now - m_phaseSentNs < 500'000'000LL) return;
    m_phaseSentNs = now;
    if (m_phaseErrors.size() < 10) {
        m_phaseErrors.clear();
        return;
    }
    // Averaged as angles on the period's circle, or early and late arrivals near the wrap
    // point would cancel out.
    const double period = double(frame.period), k = 6.283185307 / period;
    double sinSum = 0, cosSum = 0;
    for (double e : m_phaseErrors) {
        sinSum += std::sin(e * k);
        cosSum += std::cos(e * k);
    }
    const double mean = std::atan2(sinSum, cosSum) / k;
    double spread = 0;
    for (double e : m_phaseErrors) {
        double d = std::fmod(e - mean + 1.5 * period, period) - period / 2;
        spread += d * d;
    }
    spread = std::sqrt(spread / double(m_phaseErrors.size()));
    // How much later than the average each frame came, kept for five seconds. Frames run late
    // far more than early (everything on the way can only add time), so one that seems most
    // of a period early counts as the rest of it late: -20% to +80% of a period.
    for (double e : m_phaseErrors) {
        const double late = std::fmod(e - mean + 1.2 * period, period) - 0.2 * period;
        m_arrivalSpread.push_back({now, float(late)});
    }
    while (!m_arrivalSpread.empty() && now - m_arrivalSpread.front().first > 5'000'000'000LL) m_arrivalSpread.pop_front();
    m_phaseErrors.clear();
    // The margin that all but one of those frames would have made. If it stays well under a
    // period, it replaces the picture kept waiting: frames then reach the display that much
    // after decoding, not that plus a whole frame. Otherwise one picture waiting is what covers
    // the late ones, with the narrow margin it always had. A PC that can't let waiting
    // pictures run out keeps the timing it had.
    float latest = -1e30f, second = -1e30f;
    for (const auto& [when, late] : m_arrivalSpread) {
        if (late > latest) {
            second = latest;
            latest = late;
        } else if (late > second) {
            second = late;
        }
    }
    const bool known = m_arrivalSpread.size() >= 100 && now - m_arrivalSpread.front().first > 2'000'000'000LL;
    const double needed = double(second) + 0.5e6;
    const double widest = 0.8 * period;
    // Once it fits it may grow to the widest; to start fitting it has to be clearly narrower.
    const bool pcSlips = PcSlips();
    const int wanted = rc::SelectVrQueueWanted(known, pcSlips, m_debugNoWait, frame.period, needed,
                                               m_queueWanted, now, m_queueKeptUntilNs);
    if (wanted != m_queueWanted) {
        RC_LOGI("VR queue policy: wanted %d, known %d, pcSlips %d, nowait %d, needed %.1f ms, limit %.1f ms, "
                "kept %.0f ms",
                wanted, int(known), int(pcSlips), int(m_debugNoWait), needed / 1e6,
                rc::VrQueueLimitNs(frame.period, m_queueWanted) / 1e6,
                double(std::max<int64_t>(0, m_queueKeptUntilNs - now)) / 1e6);
        m_queuePolicyLogNs = now;
    } else if (now - m_queuePolicyLogNs >= 5'000'000'000LL) {
        RC_LOGD("VR queue policy: wanted %d, known %d, pcSlips %d, nowait %d, needed %.1f ms, limit %.1f ms, "
                "kept %.0f ms",
                wanted, int(known), int(pcSlips), int(m_debugNoWait), needed / 1e6,
                rc::VrQueueLimitNs(frame.period, m_queueWanted) / 1e6,
                double(std::max<int64_t>(0, m_queueKeptUntilNs - now)) / 1e6);
        m_queuePolicyLogNs = now;
    }
    m_queueWanted = wanted;
    if (m_queueWanted == 0) {
        // Wider at once, narrower slowly: a margin too narrow costs a repeated picture, one
        // too wide a millisecond.
        const double margin = std::clamp(needed, 2e6, widest);
        m_phaseMarginNs += (margin - m_phaseMarginNs) * (margin > m_phaseMarginNs ? 0.5 : 0.15);
    } else {
        const double margin = std::clamp(2.5 * spread, 2e6, 0.4 * period);
        m_phaseMarginNs = m_phaseMarginNs * 0.7 + margin * 0.3;
    }
    m_client.SendControl({{"type", rc::msg::kVrPhase}, {"shiftNs", int64_t(-mean)}});
}

// A newer picture waiting at display after display: the stream runs a frame behind. With a
// margin wide enough for how arrivals vary (m_queueWanted 0) that frame is time lost, and with
// two waiting one of them always is. The decoder gets rid of them by skipping (VideoDecoder::
// Latch), which shows, and the next late frame then repeats a picture: about once a second on
// Wi-Fi. A PC that can is asked instead to make its frames a little later for a moment, each a
// few percent after the one before: the display takes the waiting ones faster than new ones
// come, every frame is shown, and the timing ends up where it was, one display earlier. The
// numbers here were chosen on a model of this (frames arriving with Wi-Fi's kind of variation):
// about the latency the skipping gave, with a fifth of the repeated pictures and no skipped ones.
void App::CatchUpVr(VideoDecoder& decoder, int waiting, const FrameState& frame) {
    const int64_t now = rc::NowNs();
    m_flowWaiting[std::clamp(waiting, 0, 2)]++;
    if (!PcSlips() || frame.period <= 0) return;  // the decoder's own way
    if (now < m_slipUntilNs) {
        m_slipLeast = std::min(m_slipLeast, waiting);
        decoder.HoldCatchUp(m_slipUntilNs + 100'000'000LL);
        return;
    }
    if (m_slipUntilNs) {
        // It has had its time. Never fewer waiting than before: moving SteamVR's vsync didn't
        // move this game's frames, so the decoder's own way it is, for a while.
        m_slipUntilNs = 0;
        m_behindSinceNs = 0;
        if (std::min(m_slipLeast, waiting) >= m_slipFrom) {
            m_slipRetryNs = now + 60'000'000'000LL;
            RC_LOGW("VR frames: still %d waiting after the PC was asked to let them run out; skipping them instead "
                    "for the next minute", waiting);
        }
    }
    if (waiting == 0) {
        m_behindSinceNs = 0;
        return;
    }
    if (now < m_slipRetryNs) return;
    // Either the one waiting is wanted, or the PC is about to be asked: no skipping.
    decoder.HoldCatchUp(now + 1'000'000'000LL);
    // Looked at 150 ms at a time: more waiting than wanted at four displays in five. Not at
    // every one, or a single late frame would start the count again, as it did for the decoder.
    if (!m_behindSinceNs) {
        m_behindSinceNs = now;
        m_behindLeast = waiting;
        m_behindLatches = m_behindOver = 0;
    }
    m_behindLeast = std::min(m_behindLeast, waiting);
    m_behindLatches++;
    if (waiting > m_queueWanted) m_behindOver++;
    if (now - m_behindSinceNs < 150'000'000LL) return;
    const int over = m_behindOver, latches = m_behindLatches, least = m_behindLeast;
    m_behindSinceNs = 0;  // the next 150 ms count anew
    if (latches < 5 || over * 5 < latches * 4) return;
    // With no picture meant to wait, each time one does again is a frame that came later than
    // the margin, and a repeated picture. More than five times in 15 s is more often than the
    // margin was sized for (a decode that takes two frames' time looks early in the spread, not
    // late): one stays waiting for half a minute, which covers those.
    while (!m_slips.empty() && now - m_slips.front() > 15'000'000'000LL) m_slips.pop_front();
    if (m_queueWanted == 0) {
        if (m_slips.size() >= 5) {
            m_queueKeptUntilNs = now + 30'000'000'000LL;
            m_queueWanted = 1;
            m_slips.clear();
            RC_LOGI("VR frames: a picture waited again six times in 15 s after running out; one is kept waiting for 30 s");
            return;
        }
        m_slips.push_back(now);
    }
    const int excess = std::max(1, least - m_queueWanted);
    const int64_t slip = int64_t(excess) * frame.period;
    // The time the PC takes for it, and for the frames made since to get here.
    const int64_t takes = int64_t(double(slip) / rc::kVrPhaseSlipRate) + 300'000'000LL;
    m_client.SendControl({{"type", rc::msg::kVrPhase}, {"slipNs", slip}});
    m_slipUntilNs = now + takes;
    m_slipFrom = std::max(least, m_queueWanted + 1);
    m_slipLeast = m_slipFrom;
    m_flowSlips++;
    decoder.HoldCatchUp(m_slipUntilNs + 100'000'000LL);
    RC_LOGI("VR frames: %d waiting at %d of %d displays (%d wanted); the PC makes its frames %.1f ms later over the "
            "next %.0f ms",
            m_slipFrom, over, latches, m_queueWanted, double(slip) / 1e6, double(takes) / 1e6);
}

void App::AddStages(const double (&ms)[kStageCount]) {
    // TASK-LATENCY-METER-FIX-2026-11-22 §1.2: no sample is dropped any more. The old
    // filter threw away whole frames' stages (below -2 or at 1000 and up), so a clock
    // offset error pushing the biggest stage (the game) below -2 removed it from the
    // sum and the stages fell visibly short of the total. Every stage now counts every
    // frame: negatives as zero, extremes capped at a second (see AddStageSamples).
    AddStageSamples(m_stageSum, m_stageFrames, ms);
}

void App::RenderEyes(const FrameState& frame, float dt) {
    const Environment env = EnvironmentFromKey(m_settings.environment);
    const bool inVr = m_mode == Mode::Vr;
    m_sky.Prepare(inVr ? Environment::Passthrough : env, m_time);
    m_windows.SortForDrawing(frame.head.position);
    for (int eye = 0; eye < 2; eye++) {
        if (!m_xr.BindEye(eye)) continue;
        glDisable(GL_SCISSOR_TEST);
        glDepthMask(GL_TRUE);
        glClearColor(0, 0, 0, 0);
        glClearDepthf(1.f);
#ifdef RINCAST_PICO_LEGACY
        // Single-layer composite fallback: blit the eye's half of the VR stream into the
        // bound eye FBO before drawing any Sky/UI/lasers on top. Skip color clear when the
        // full-eye blit overwrites every pixel (saves a full-screen tile clear on Adreno 630).
        const bool blitVr = inVr && m_vrHasFrame && !m_vrSwapchain.fbos.empty() && m_vrSwapchain.fbos[0] &&
                            m_vrSwapchain.width >= 2 && m_vrSwapchain.height > 0;
        if (blitVr) {
            const GLenum colorAtt = GL_COLOR_ATTACHMENT0;
            glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &colorAtt);
            glClear(GL_DEPTH_BUFFER_BIT);
            GLint eyeFbo = 0;
            glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &eyeFbo);
            const int halfW = m_vrSwapchain.width / 2;
            const int srcX0 = eye * halfW;
            const int srcX1 = srcX0 + halfW;
            glBindFramebuffer(GL_READ_FRAMEBUFFER, m_vrSwapchain.fbos[0]);
            glBindFramebuffer(GL_DRAW_FRAMEBUFFER, static_cast<GLuint>(eyeFbo));
            glBlitFramebuffer(srcX0, 0, srcX1, m_vrSwapchain.height, 0, 0, m_xr.EyeWidth(), m_xr.EyeHeight(),
                              GL_COLOR_BUFFER_BIT, GL_LINEAR);
            glBindFramebuffer(GL_FRAMEBUFFER, static_cast<GLuint>(eyeFbo));
            glViewport(0, 0, m_xr.EyeWidth(), m_xr.EyeHeight());
        } else {
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
        }
#else
        glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
#endif
        const EyeView& v = frame.eyes[eye];
        const Mat4 viewProj = v.projection * v.view;

        // Environment (or hyperspace). In VR the game stream is underneath; we only
        // draw the fading tunnel on top of it.
        const Environment drawEnv = inVr ? Environment::Passthrough : env;
        m_sky.Draw(v.projection, v.pose.orientation, drawEnv, m_time, m_settings.skyBrightness, m_warp, m_warpPhase,
                   m_tunnelOrientation);

        m_scene.SetViewProjection(viewProj, v.pose.position);
        m_windows.Draw(m_scene);
        if (!m_xr.PassthroughMaskActive()) m_hands.Draw(viewProj, v.pose.position);

        // Lasers.
        for (int h = 0; h < 2; h++) {
            const auto& r = m_rays[h];
            if (!r.valid) continue;
            const WindowHit& hit = m_hits[h];
            const float len = hit.window ? hit.distance : 2.5f;
            const Vec3 end = r.origin + r.dir * len;
            const float press = r.triggerDown ? 1.f : 0.f;
            const bool onMonitor = hit.window && hit.window->kind == WindowKind::Video && hit.zone == HitZone::Content;
            const bool secondaryOnMonitor = onMonitor && m_mode == Mode::Desktop && h != m_lastMouseHand;
            const Color start = secondaryOnMonitor
                                    ? Color(0.35f, 0.85f, 1.0f, 0.55f)
                                    : Color(0.86f, 0.95f, 1.0f, 0.48f);
            const Color baseTip = secondaryOnMonitor
                                      ? Color(0.35f, 0.85f, 1.0f, 0.95f)
                                      : Color(1.0f, 1.0f, 1.0f, hit.window ? 0.92f : 0.68f);
            const Color tip = Mix(baseTip, Color(0.42f, 0.72f, 1.0f, 1.0f), press);
            // A wide translucent blue halo under the bright core: the old single thin white beam
            // washed out against bright desktop content and faded to nothing at the controller.
            const Color glowStart = secondaryOnMonitor ? Color(0.20f, 0.68f, 1.0f, 0.20f)
                                                      : Color(0.24f, 0.66f, 1.0f, 0.14f);
            const Color glowEnd = secondaryOnMonitor ? Color(0.20f, 0.68f, 1.0f, 0.48f)
                                                     : Color(0.24f, 0.66f, 1.0f, 0.34f);
            // Keep far beams readable without letting a controller at arm's length turn into a wall
            // of light; the same distance compensation applies to the landing reticle below.
            const float beamScale = std::clamp(len / 1.4f, 0.85f, 1.75f);
            const float beamW = (secondaryOnMonitor ? 0.0062f : 0.0050f) * beamScale;
            const Vec3 from = r.origin + r.dir * 0.03f;
            m_scene.Beam(from, end, beamW * 2.6f, glowStart, glowEnd);
            m_scene.Beam(from, end, beamW, start, tip);
            if (!m_hands.Visible(h)) m_scene.ControllerOrb(m_input.Hand(h).aim, Color(1, 1, 1, 0.85f));
            if (hit.window) {
                // Distance-compensated reticle: roughly constant angular size, with a small flash
                // on trigger-down so a click is visibly acknowledged even over a bright desktop.
                const float aimScale = std::clamp(hit.distance / 1.3f, 0.85f, 1.9f) * (press > 0.f ? 1.22f : 1.f);
                if (secondaryOnMonitor) {
                    // When the other hand owns the PC cursor, draw a bright, larger cyan aim dot
                    // with a white core so the user can clearly see where this hand is pointing.
                    m_scene.Dot(hit.point, hit.normal, 0.0125f * aimScale, Color(0.22f, 0.80f, 1.0f, 0.95f));
                    m_scene.Dot(hit.point, hit.normal, 0.0058f * aimScale, Color(1.0f, 1.0f, 1.0f, 1.0f));
                } else if (onMonitor) {
                    // The streamed desktop already draws Windows' own tiny arrow in the video; a
                    // clear cyan halo and bright white core make the laser's exact aim point easy
                    // to find without relying on that low-resolution cursor alone.
                    m_scene.Dot(hit.point, hit.normal, 0.0135f * aimScale, Color(0.20f, 0.80f, 1.0f, 0.92f));
                    m_scene.Dot(hit.point, hit.normal, 0.0062f * aimScale, Color(1.0f, 1.0f, 1.0f, 1.0f));
                } else {
                    m_scene.Dot(hit.point, hit.normal, 0.0088f * aimScale, Color(0.20f, 0.80f, 1.0f, 0.72f));
                    m_scene.Dot(hit.point, hit.normal, 0.0048f * aimScale, Color(1.0f, 1.0f, 1.0f, 1.0f));
                }
            }
        }
        const GLenum depthAttachment = GL_DEPTH_ATTACHMENT;
        glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &depthAttachment);
    }
    (void)dt;
}

void App::UpdateStatsLayer(Window* stats, bool active, float dt) {
#ifdef RINCAST_PICO_LEGACY
    if (stats) stats->canvasLayer = false;
    m_statsLayerActive = false;
    (void)active;
    (void)dt;
    return;
#endif
    if (stats) {
        const bool wasCanvasLayer = stats->canvasLayer;
        stats->canvasLayer = active && m_statsLayer.handle;
        if (wasCanvasLayer && !stats->canvasLayer) stats->needsRedraw = true;
    }
    m_statsLayerActive = active && m_statsLayer.handle && m_statsDrawnNs;
    if (!active || !stats) {
        m_statsDrawnNs = 0;  // the next time, draw at once
        return;
    }
    const int w = std::max(2, (int(stats->canvasW * stats->rtScale + 0.5f) + 1) & ~1);
    const int h = std::max(2, (int(stats->canvasH * stats->rtScale + 0.5f) + 1) & ~1);
    if (m_statsLayer.handle && (m_statsLayer.width != w || m_statsLayer.height != h || m_statsLayer.needsRecreate)) {
        if (!m_xr.DestroySwapchain(m_statsLayer)) {
            stats->canvasLayer = false;
            stats->needsRedraw = true;
            m_statsLayerActive = false;
            return;
        }
    }
    if (!m_statsLayer.handle && !m_xr.CreateSwapchain(w, h, GL_SRGB8_ALPHA8, 1, false, m_statsLayer, 1, "stats")) return;
    if (m_statsLayer.imageAcquired && !m_xr.ReleaseImage(m_statsLayer)) {
        stats->canvasLayer = false;
        stats->needsRedraw = true;
        m_statsLayerActive = false;
        return;
    }
    stats->canvasLayer = true;
    // Its numbers change once a second.
    const int64_t now = rc::NowNs();
    if (m_statsDrawnNs && now - m_statsDrawnNs < 250'000'000LL) return;
    const GLuint fbo = m_xr.AcquireImage(m_statsLayer);
    if (!fbo) {
        stats->canvasLayer = false;
        stats->needsRedraw = true;
        m_statsLayerActive = false;
        return;
    }
    m_windows.RenderCanvasTo(*stats, fbo, w, h, dt, m_time);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glFlush();
    if (!m_xr.ReleaseImage(m_statsLayer)) {
        stats->canvasLayer = false;
        stats->needsRedraw = true;
        m_statsLayerActive = false;
        return;
    }
    m_statsDrawnNs = now;
    m_statsLayerActive = true;
}

void App::UpdateUiLayers() {
#ifdef RINCAST_PICO_LEGACY
    return;
#endif
    // The headset composes up to 16 layers; the game, monitors, the overlay, passthrough and
    // the eye images come first.
    constexpr int kMaxUiLayers = 6;
    int used = 0;
    // Prioritize the keyboard window so it always receives a compositor layer slot ahead of
    // other UI panels when the runtime layer budget is tight.
    m_orderedUiWindows.clear();
    m_orderedUiWindows.reserve(m_windows.All().size());
    for (const auto& wp : m_windows.All()) {
        if (wp->kind == WindowKind::Ui && wp->id == "keyboard") m_orderedUiWindows.push_back(wp.get());
    }
    for (const auto& wp : m_windows.All()) {
        if (wp->kind == WindowKind::Ui && wp->id != "keyboard") m_orderedUiWindows.push_back(wp.get());
    }
    for (Window* wp : m_orderedUiWindows) {
        Window& w = *wp;
        // Visibility is immediate (no fade animation), so a visible window is layered right away.
        const bool layer = m_settings.sharpLayers && !w.canvasLayer && !w.removed && w.visible &&
                           (w.curveRadius == 0 || m_xr.CylinderLayers()) && w.rt.fbo && used < kMaxUiLayers;
        w.layerBacked = false;
        w.layerOverlay = false;
        if (!layer) {
            w.layerCurrent = false;
            continue;
        }
        XrSwapchainGl& sc = m_uiLayers[w.id];
        const int width = w.rt.color.width, height = w.rt.color.height;
        // ROUND32 H2: `needsRecreate` is the bounded-wait give-up (xr_session_logic.h); rebuilding the
        // layer's swapchain is what gets its images back.
        if (sc.handle && (sc.width != width || sc.height != height || sc.needsRecreate)) {
            if (!m_xr.DestroySwapchain(sc)) continue;
        }
        if (!sc.handle) {
            w.layerCurrent = false;
            if (!m_xr.CreateSwapchain(width, height, GL_SRGB8_ALPHA8, 1, false, sc, 1, w.id.c_str())) continue;
        }
        // A failed release leaves the runtime image acquired. Retry that ownership hand-back
        // before drawing or reusing this layer; never submit it while it is still acquired.
        if (sc.imageAcquired && !m_xr.ReleaseImage(sc)) {
            w.layerCurrent = false;
            continue;
        }
        // A layer shows the image last released into it: an unchanged canvas needn't be copied
        // again every frame.
        // Keep interactive UI quad layers in underlays (above m_vrLayer, below the eye projection
        // layer) so controller laser beams and aiming dots render on top of the VR menu bar.
        if (w.layerCurrent && !w.canvasRedrawn && !sc.imageAcquired) {
            w.layerBacked = true;
            w.layerOverlay = false;
            used++;
            continue;
        }
        // Pixel for pixel: the canvas was just drawn at this size; visible panels show immediately.
        const GLuint fbo = m_xr.AcquireImage(sc);
        if (!fbo) {
            w.layerCurrent = false;
            continue;
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, w.rt.fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, fbo);
        glBlitFramebuffer(0, 0, width, height, 0, 0, width, height, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glFlush();
        if (!m_xr.ReleaseImage(sc)) {
            w.layerCurrent = false;
            continue;
        }
        w.layerBacked = true;
        w.layerOverlay = false;
        w.layerCurrent = true;
        used++;
    }
    // Windows that are gone, hidden, or moved to a dedicated canvasLayer give their images back.
    for (auto it = m_uiLayers.begin(); it != m_uiLayers.end();) {
        const Window* w = m_windows.Find(it->first);
        if (!w || w->removed || w->canvasLayer || !w->visible) {
            if (!m_xr.DestroySwapchain(it->second)) {
                ++it;
                continue;
            }
            it = m_uiLayers.erase(it);
        } else {
            ++it;
        }
    }
}

void App::BuildLayers(const FrameState& frame, bool hasEyeProjection) {
    m_underlays.clear();
    m_overlays.clear();
    m_quadLayers.clear();
    m_cylinderLayers.clear();
    m_layerSettings.clear();
#ifdef RINCAST_PICO_LEGACY
    // Legacy PVR composites VR + UI into the eye FBOs directly; OpenXR layers are unused.
    (void)frame;
    (void)hasEyeProjection;
    return;
#endif
    // Parallel priority metadata (4=stream/projection, 3=keyboard, 2=other UI, 1=stats)
    // so runtime maxLayerCount trimming drops lowest-priority layers first while preserving
    // the visual stacking order of all surviving layers.
    struct LayerMeta {
        int priority;
        const char* role;
    };
    constexpr size_t kMaxLayerMeta = 64;
    LayerMeta underlayMeta[kMaxLayerMeta];
    LayerMeta overlayMeta[kMaxLayerMeta];
    size_t underlayMetaCount = 0;
    size_t overlayMetaCount = 0;
    const auto pushUnderlayMeta = [&](const LayerMeta& m) {
        if (underlayMetaCount < kMaxLayerMeta) underlayMeta[underlayMetaCount++] = m;
    };
    const auto pushOverlayMeta = [&](const LayerMeta& m) {
        if (overlayMetaCount < kMaxLayerMeta) overlayMeta[overlayMetaCount++] = m;
    };

    // VR stream: the PC frame with the exact pose it was rendered for; the Quest
    // compositor reprojects it to the current head pose.
    const bool vrProjectable =
        m_vrSplitEyes
            ? (m_mode == Mode::Vr && m_vrHasFrame && VrSwapchainReady() && !VrSwapchainAcquired())
            : (m_mode == Mode::Vr && m_vrHasFrame && m_vrSwapchain.handle && !m_vrSwapchain.imageAcquired);
    if (vrProjectable) {
        const Pose head = SanitizePose(
            {{m_vrMeta.renderPose.orientation[0], m_vrMeta.renderPose.orientation[1],
              m_vrMeta.renderPose.orientation[2], m_vrMeta.renderPose.orientation[3]},
             {m_vrMeta.renderPose.position[0], m_vrMeta.renderPose.position[1], m_vrMeta.renderPose.position[2]}});
        const float ipd = m_vrMeta.ipd > 0.04f ? m_vrMeta.ipd : 0.063f;
        for (int eye = 0; eye < 2; eye++) {
            XrCompositionLayerProjectionView& v = m_vrViews[eye];
            v = {XR_TYPE_COMPOSITION_LAYER_PROJECTION_VIEW};
            const Pose eyePose = head * Pose{{}, {eye == 0 ? -ipd / 2 : ipd / 2, 0, 0}};
            v.pose = ToXr(eyePose);
            const float* t = m_vrMeta.fovTan[eye];
            v.fov = {-std::atan(t[0]), std::atan(t[1]), std::atan(t[2]), -std::atan(t[3])};
            if (m_vrSplitEyes) {
                v.subImage.swapchain = m_vrEyeSwapchains[eye].handle;
                v.subImage.imageRect.offset = {0, 0};
                v.subImage.imageRect.extent = {m_vrEyeSwapchains[eye].width, m_vrEyeSwapchains[eye].height};
            } else {
                v.subImage.swapchain = m_vrSwapchain.handle;
                v.subImage.imageRect.offset = {eye * m_vrSwapchain.width / 2, 0};
                v.subImage.imageRect.extent = {m_vrSwapchain.width / 2, m_vrSwapchain.height};
            }
        }
        m_vrLayer = {XR_TYPE_COMPOSITION_LAYER_PROJECTION};
        m_vrLayer.space = m_xr.AppSpace();
        m_vrLayer.viewCount = 2;
        m_vrLayer.views = m_vrViews;
        // Sharpening is applied continuously in GLSL (CAS or SGSR1 uSharpen) rather than fixed
        // XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SHARPENING_BIT_FB to preserve slider granularity
        // and avoid double-sharpening on Quest/FB runtimes.
        m_underlays.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_vrLayer));
        pushUnderlayMeta({4, "projection"});
    }

    if (m_statsLayerActive && m_statsLayer.handle && !m_statsLayer.imageAcquired) {
        if (Window* w = m_windows.Find("stats")) {
            const void* next = nullptr;
            if (m_xr.LayerSettings()) {
                XrCompositionLayerSettingsFB s{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
                s.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SUPER_SAMPLING_BIT_FB;
                m_layerSettings.push_back(s);
                next = &m_layerSettings.back();
            }
            XrCompositionLayerQuad q{XR_TYPE_COMPOSITION_LAYER_QUAD};
            q.next = next;
            // The canvas is premultiplied, and its rounded corners are see-through.
            q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            q.space = m_xr.AppSpace();
            q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            q.subImage.swapchain = m_statsLayer.handle;
            q.subImage.imageRect.extent = {m_statsLayer.width, m_statsLayer.height};
            q.pose = ToXr(w->pose);
            q.size = {w->widthM, w->HeightM()};
            m_quadLayers.push_back(q);
            m_overlays.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_quadLayers.back()));
            pushOverlayMeta({1, "stats"});
        }
    }

    // Desktop monitors first, then UI. Both stay under the eye projection so controller
    // beams remain visible, but the taskbar menu must composite above the streamed
    // desktop even when recenter leaves the two almost coplanar.
    if (m_mode == Mode::Desktop) {
        for (Window* w : m_windows.DrawOrder()) {
            if (w->kind == WindowKind::Ui) continue;
            if (w->id.rfind("monitor-", 0) != 0) continue;
            const auto it = m_monitorLayers.find(uint8_t(std::atoi(w->id.c_str() + 8)));
            if (it == m_monitorLayers.end()) continue;
            const uint8_t id = it->first;
            XrSwapchainGl& sc = it->second;
            if (!sc.handle || sc.imageAcquired || !w->layerBacked || (w->curveRadius > 0 && !m_xr.CylinderLayers()) ||
                !w->visible || w->appear < 0.98f || !m_monitorFresh[id])
                continue;
            const void* next = nullptr;
            if (m_xr.LayerSettings()) {
                XrCompositionLayerSettingsFB s{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
                s.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SUPER_SAMPLING_BIT_FB |
                               XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SHARPENING_BIT_FB;
                m_layerSettings.push_back(s);
                next = &m_layerSettings.back();
            }
            if (w->curveRadius > 0) {
                XrCompositionLayerCylinderKHR c{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
                c.next = next;
                c.space = m_xr.AppSpace();
                c.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                c.subImage.swapchain = sc.handle;
                c.subImage.imageRect.extent = {sc.width, sc.height};
                // Cylinder centre sits `radius` in front of the window surface.
                c.pose = ToXr({w->pose.orientation, w->pose.Transform({0, 0, w->curveRadius})});
                c.radius = w->curveRadius;
                c.centralAngle = std::clamp(w->widthM / w->curveRadius, 0.01f, 2.f * kPi - 0.01f);
                c.aspectRatio = w->widthM / std::max(1e-4f, w->HeightM());
                m_cylinderLayers.push_back(c);
                m_underlays.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_cylinderLayers.back()));
                pushUnderlayMeta({4, "monitor"});
            } else {
                XrCompositionLayerQuad q{XR_TYPE_COMPOSITION_LAYER_QUAD};
                q.next = next;
                q.space = m_xr.AppSpace();
                q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
                q.subImage.swapchain = sc.handle;
                q.subImage.imageRect.extent = {sc.width, sc.height};
                q.pose = ToXr(w->pose);
                q.size = {w->widthM, w->HeightM()};
                m_quadLayers.push_back(q);
                m_underlays.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_quadLayers.back()));
                pushUnderlayMeta({4, "monitor"});
            }
        }
    }
    for (Window* w : m_windows.DrawOrder()) {
        if (w->kind != WindowKind::Ui) continue;
        const auto it = m_uiLayers.find(w->id);
        if (!w->layerBacked || (w->curveRadius > 0 && !m_xr.CylinderLayers()) || it == m_uiLayers.end() ||
            !it->second.handle || it->second.imageAcquired)
            continue;
        const void* next = nullptr;
        if (m_xr.LayerSettings()) {
            XrCompositionLayerSettingsFB s{XR_TYPE_COMPOSITION_LAYER_SETTINGS_FB};
            s.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SUPER_SAMPLING_BIT_FB;
            m_layerSettings.push_back(s);
            next = &m_layerSettings.back();
        }
        XrCompositionLayerBaseHeader* hdr = nullptr;
        if (w->curveRadius > 0) {
            XrCompositionLayerCylinderKHR c{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};
            c.next = next;
            // Premultiplied, with see-through rounded corners (keeps curved keyboard razor sharp).
            c.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            c.space = m_xr.AppSpace();
            c.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            c.subImage.swapchain = it->second.handle;
            c.subImage.imageRect.extent = {it->second.width, it->second.height};
            c.pose = ToXr({w->pose.orientation, w->pose.Transform({0, 0, w->curveRadius})});
            c.radius = w->curveRadius;
            c.centralAngle = std::clamp(w->widthM / w->curveRadius, 0.01f, 2.f * kPi - 0.01f);
            c.aspectRatio = w->widthM / w->HeightM();
            m_cylinderLayers.push_back(c);
            hdr = reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_cylinderLayers.back());
        } else {
            XrCompositionLayerQuad q{XR_TYPE_COMPOSITION_LAYER_QUAD};
            q.next = next;
            // Premultiplied, with see-through rounded corners (as the overlay above).
            q.layerFlags = XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;
            q.space = m_xr.AppSpace();
            q.eyeVisibility = XR_EYE_VISIBILITY_BOTH;
            q.subImage.swapchain = it->second.handle;
            q.subImage.imageRect.extent = {it->second.width, it->second.height};
            q.pose = ToXr(w->pose);
            q.size = {w->widthM, w->HeightM()};
            m_quadLayers.push_back(q);
            hdr = reinterpret_cast<XrCompositionLayerBaseHeader*>(&m_quadLayers.back());
        }
        const LayerMeta meta = (w->id == "keyboard") ? LayerMeta{3, "keyboard"} : LayerMeta{2, "ui"};
        if (w->layerOverlay) {
            m_overlays.push_back(hdr);
            pushOverlayMeta(meta);
        } else {
            m_underlays.push_back(hdr);
            pushUnderlayMeta(meta);
        }
    }
#ifndef RINCAST_PICO_LEGACY
    // Priority-preserving trim before EndFrame: drop lowest-priority layers (stats=1 -> ui=2 -> keyboard=3)
    // while keeping visual stacking order of all surviving layers intact.
    // Match EndFrame's exact extra layer count: passthrough layer (when active with handle) + eye projection layer.
    const uint32_t maxLayers = m_xr.MaxLayerCount();
    const uint32_t reserved = (m_xr.HasPassthroughLayer() ? 1u : 0u) + (hasEyeProjection ? 1u : 0u);
    if (maxLayers > reserved && underlayMetaCount == m_underlays.size() && overlayMetaCount == m_overlays.size()) {
        const size_t budget = size_t(maxLayers - reserved);
        std::string droppedRoles;
        size_t droppedCount = 0;
        while (m_underlays.size() + m_overlays.size() > budget) {
            int minPrio = 4;  // Never drop priority 4 (projection/monitor) if lower-priority layers exist.
            bool inOverlay = false;
            size_t dropIdx = SIZE_MAX;
            for (size_t i = 0; i < overlayMetaCount; ++i) {
                if (overlayMeta[i].priority < minPrio) {
                    minPrio = overlayMeta[i].priority;
                    inOverlay = true;
                    dropIdx = i;
                }
            }
            for (size_t i = 0; i < underlayMetaCount; ++i) {
                if (underlayMeta[i].priority < minPrio) {
                    minPrio = underlayMeta[i].priority;
                    inOverlay = false;
                    dropIdx = i;
                }
            }
            if (dropIdx == SIZE_MAX) break;
            const char* role = inOverlay ? overlayMeta[dropIdx].role : underlayMeta[dropIdx].role;
            if (!droppedRoles.empty()) droppedRoles += ",";
            droppedRoles += role;
            ++droppedCount;
            if (inOverlay) {
                m_overlays.erase(m_overlays.begin() + ptrdiff_t(dropIdx));
                for (size_t j = dropIdx + 1; j < overlayMetaCount; ++j) overlayMeta[j - 1] = overlayMeta[j];
                --overlayMetaCount;
            } else {
                m_underlays.erase(m_underlays.begin() + ptrdiff_t(dropIdx));
                for (size_t j = dropIdx + 1; j < underlayMetaCount; ++j) underlayMeta[j - 1] = underlayMeta[j];
                --underlayMetaCount;
            }
        }
        if (droppedCount > 0) {
            static int64_t s_lastTrimWarnNs = 0;
            const int64_t nowNs = rc::NowNs();
            if (!s_lastTrimWarnNs || nowNs - s_lastTrimWarnNs >= 5'000'000'000LL) {
                s_lastTrimWarnNs = nowNs;
                RC_LOGW("OpenXR layer budget %u exceeded; dropped %zu layers (roles=%s)", maxLayers, droppedCount,
                        droppedRoles.c_str());
            }
        }
    }
#endif
    (void)frame;
}

void App::CreateWindows() {
    screens::Build(*this, m_windows);
    ApplyAccessibility();
    if (!m_settings.manualPc.empty()) SetManualPc(m_settings.manualPc);
    rc::NetAddress lastAddress;
    if (rc::NetAddress::Parse(m_settings.lastPcAddress, rc::kDiscoveryPort, lastAddress)) m_discovery.AddProbeTarget(lastAddress);
}

std::string App::CompatibilityDiagnostic() const {
#ifdef RINCAST_PICO_LEGACY
    const char* loader = "legacy-pvr";
#else
    const char* loader = xrloader::Name();
#endif
    const char* family = m_headset ? m_headset->Family() : "?";
    return rc::StrFormat("%s | %s | %s | Tier:%s",
                         family, loader ? loader : "OpenXR",
                         m_xr.IsSrgbSwapchain() ? "sRGB" : "RGBA8",
                         m_gpuTier.empty() ? "Mid" : m_gpuTier.c_str());
}

}  // namespace rv

// ---------------------------------------------------------------------------

#ifdef __ANDROID__
void android_main(android_app* app) {
    rv::App rincast(app);
    rincast.Run();
}
#else
int main() {
    rv::App rincast(nullptr);
    rincast.Run();
    return 0;
}
#endif
