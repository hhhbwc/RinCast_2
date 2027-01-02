#include "app.h"
#include "https_url.h"
#include "vr/face_share.h"
#include "net/firewall.h"
#include <shellapi.h>
#include <timeapi.h>
#include <winsvc.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <ctime>
#include <fstream>
#include <stdexcept>
#include <vector>

#include "audio/audio.h"
#include "input/input_injector.h"
#include "audio/steam_devices.h"
#include "rc/platform.h"
#include "rc/project.h"
#include "rc/protocol.h"
#include "session/client_session.h"
#include "settings.h"
#include "util_log_filter.h"  // the three log-detail tiers behind Settings::logLevel
#include "version.h"
#include "vr/steamvr.h"

#ifdef _WIN32
#pragma comment(lib, "winmm.lib")
#endif

namespace rcs {

namespace {

constexpr size_t kMaxStreamerLogBytes = 64 * 1024 * 1024;
constexpr int64_t kLogReopenBackoffNs = 5'000'000'000LL;

std::mutex g_logFileMutex;
std::ofstream g_logFile;
std::filesystem::path g_logPath;
size_t g_logBytes = 0;
int64_t g_logReopenAfterNs = 0;
int64_t g_logRotateAfterNs = 0;
std::atomic<bool> g_recordLogs{true};
// Settings::logLevel, live: 0 minimal / 1 standard / 2 full (util_log_filter.h).
// Separate from g_recordLogs on purpose - the switch says whether there is a file at
// all, the tier says what may go into it. Standard until App::Init reads the setting,
// so the lines logged before that are filtered by the default rather than by nothing.
std::atomic<int> g_logLevel{logfilter::kDetailStandard};

// Build the engine source list from persisted settings. An empty oscEyeSources list keeps
// the legacy behavior: a single Subscribe to 127.0.0.1:externalEyeOscPort.
std::vector<OscEyeSourceConfig> BuildOscEyeSources(const Settings& s) {
    std::vector<OscEyeSourceConfig> out;
    if (s.oscEyeSources.empty()) {
        OscEyeSourceConfig src;
        src.id = "primary";
        src.mode = OscTransportMode::Subscribe;
        src.port = static_cast<uint16_t>(std::clamp(s.externalEyeOscPort, 1, 65535));
        src.priority = 0;
        src.enabled = s.externalEyeTracking;
        src.bindAddress = "127.0.0.1";
        out.push_back(std::move(src));
        return out;
    }
    out.reserve(s.oscEyeSources.size());
    int index = 0;
    for (const auto& src : s.oscEyeSources) {
        OscEyeSourceConfig cfg;
        cfg.id = "src" + std::to_string(index++);
        cfg.mode = src.kind == "listen" ? OscTransportMode::Listen : OscTransportMode::Subscribe;
        cfg.port = src.port;
        cfg.priority = src.priority;
        cfg.enabled = s.externalEyeTracking && src.enabled;
        cfg.bindAddress = src.address.empty() ? "127.0.0.1" : src.address;
        out.push_back(std::move(cfg));
    }
    return out;
}

// Per-source diagnosis for the Web UI; mirrors OscEyeSourceStatus fields the page renders.
json OscEyeSourcesStatusJson(const std::vector<OscEyeSourceStatus>& sources) {
    json arr = json::array();
    for (const auto& s : sources) {
        arr.push_back({{"id", s.id},
                       {"kind", s.mode == OscTransportMode::Listen ? "listen" : "subscribe"},
                       {"port", s.port},
                       {"priority", s.priority},
                       {"enabled", s.enabled},
                       {"listening", s.listening},
                       {"active", s.active},
                       {"selected", s.selected},
                       {"bindError", s.bindError},
                       {"localPort", s.localPort},
                       {"rateHz", s.rateHz},
                       {"lastNormX", s.lastNormX},
                       {"lastNormY", s.lastNormY},
                       {"lastAddress", s.lastAddress},
                       {"unrecognizedPackets", s.unrecognizedPackets},
                       {"subscribeCount", s.subscribeCount},
                       {"unsubscribeCount", s.unsubscribeCount},
                       {"bindAttempts", s.bindAttempts},
                       {"bindCount", s.bindCount},
                       {"rebindCount", s.rebindCount},
                       {"lastPacketNs", s.lastPacketNs},
                       {"lastGazeNs", s.lastGazeNs}});
    }
    return arr;
}

void OpenStreamerLogLocked(bool rotate) {
    if (g_logPath.empty()) return;
    const int64_t nowNs = rc::NowNs();
    std::error_code ec;
    std::filesystem::create_directories(g_logPath.parent_path(), ec);
    bool truncate = false;
    if (rotate) {
        // Keep three previous runs. Two restarts used to erase the freeze that the
        // next live test needed, because streamer.previous.log was overwritten.
        const auto dir = g_logPath.parent_path();
        std::error_code rotEc;
        std::filesystem::remove(dir / L"streamer.previous3.log", rotEc);
        rotEc.clear();
        std::filesystem::rename(dir / L"streamer.previous2.log", dir / L"streamer.previous3.log", rotEc);
        rotEc.clear();
        std::filesystem::rename(dir / L"streamer.previous.log", dir / L"streamer.previous2.log", rotEc);
        rotEc.clear();
        std::filesystem::rename(g_logPath, dir / L"streamer.previous.log", rotEc);
        // Truncate and reset the byte counter only when the old log was moved aside or absent.
        // If rename() fails (e.g. Windows sharing lock), append to the existing log and defer rotation.
        std::error_code existsEc;
        const bool missing = !std::filesystem::exists(g_logPath, existsEc) && !existsEc;
        if (!rotEc || missing) {
            truncate = true;
            g_logBytes = 0;
            g_logRotateAfterNs = 0;
        } else {
            ec.clear();
            const auto sz = std::filesystem::file_size(g_logPath, ec);
            g_logBytes = ec ? 0 : size_t(sz);
            g_logRotateAfterNs = nowNs + kLogReopenBackoffNs;
        }
    } else {
        const auto sz = std::filesystem::file_size(g_logPath, ec);
        g_logBytes = ec ? 0 : size_t(sz);
    }
    g_logFile.open(g_logPath, std::ios::out | (truncate ? std::ios::trunc : std::ios::app));
    g_logReopenAfterNs = g_logFile.is_open() ? 0 : nowNs + kLogReopenBackoffNs;
}

void CloseStreamerLog() {
    std::lock_guard lock(g_logFileMutex);
    if (g_logFile.is_open()) {
        g_logFile.flush();
        g_logFile.close();
    }
    g_logReopenAfterNs = 0;
    g_logRotateAfterNs = 0;
}

void PruneOldHmdLogs(const std::filesystem::path& logsDir, size_t keep = 20) {
    std::error_code ec;
    std::vector<std::pair<std::filesystem::file_time_type, std::filesystem::path>> files;
    for (const auto& entry : std::filesystem::directory_iterator(logsDir, ec)) {
        if (ec) break;
        if (!entry.is_regular_file(ec)) continue;
        const std::wstring name = entry.path().filename().wstring();
        if (name.rfind(L"hmd-", 0) == 0 && name.size() > 8 && name.ends_with(L".log")) {
            auto mtime = entry.last_write_time(ec);
            if (!ec) files.emplace_back(mtime, entry.path());
        }
    }
    if (files.size() <= keep) return;
    std::sort(files.begin(), files.end(), [](const auto& a, const auto& b) { return a.first > b.first; });
    for (size_t i = keep; i < files.size(); ++i) std::filesystem::remove(files[i].second, ec);
}

void FileLogSink(rc::LogLevel level, const char* message) {
    static const char* names[] = {"DEBUG", "INFO ", "WARN ", "ERROR"};
    const char* text = message ? message : "";
    const int idx = std::clamp(int(level), 0, 3);
    // Log detail (Settings::logLevel) decides before anything is formatted, so a line
    // the user asked not to keep costs one relaxed load and one prefix walk. Minimal
    // keeps Warn/Error plus the session milestones; standard keeps Info and up, which
    // drops the per-second telemetry now that those lines log at Debug; full keeps all.
    if (!logfilter::KeepsOwnLine(g_logLevel.load(std::memory_order_relaxed), level, text)) return;
    if (g_recordLogs.load(std::memory_order_relaxed)) {
        const auto now = std::chrono::system_clock::now();
        const std::time_t t = std::chrono::system_clock::to_time_t(now);
        std::tm tm{};
        localtime_s(&tm, &t);
        char ts[32];
        std::strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &tm);
        std::lock_guard lock(g_logFileMutex);
        if (g_recordLogs.load(std::memory_order_relaxed)) {
            if (!g_logFile.is_open() && rc::NowNs() >= g_logReopenAfterNs) OpenStreamerLogLocked(false);
            if (g_logFile) {
                g_logFile << ts << " " << names[idx] << " " << text << "\n" << std::flush;
                g_logBytes += std::strlen(ts) + 1 + 5 + 1 + std::strlen(text) + 1;
                if (g_logBytes >= kMaxStreamerLogBytes && rc::NowNs() >= g_logRotateAfterNs) {
                    g_logFile.close();
                    OpenStreamerLogLocked(true);
                }
            }
        }
        // Held to the same threshold and recording gate as the file.
        OutputDebugStringA(text);
        OutputDebugStringA("\n");
    }
}

std::wstring CurrentExePath() {
    wchar_t exe[MAX_PATH];
    const DWORD len = GetModuleFileNameW(nullptr, exe, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) return {};
    return std::wstring(exe, len);
}

json FirewallStatusToJson(const firewall::Status& fw) {
    return {{"otherNetworksOpen", fw.otherNetworksOpen},
            {"publicInUse", fw.publicInUse},
            {"publicAllowed", fw.publicAllowed},
            {"publicUnguarded", fw.publicUnguarded},
            {"usbAdapter", fw.usbAdapter},
            {"usbOpen", fw.usbOpen}};
}

PlayspaceHotkeyConfig BuildPlayspaceConfig(const Settings& s) {
    PlayspaceHotkeyConfig cfg{};
    cfg.enabled = s.playspaceEnabled;
    if (s.playspaceModifier == "ctrl+shift") {
        cfg.modifier = PlayspaceModifier::CtrlShift;
    } else if (s.playspaceModifier == "alt+shift") {
        cfg.modifier = PlayspaceModifier::AltShift;
    } else {
        cfg.modifier = PlayspaceModifier::CtrlAlt;
    }
    cfg.moveSpeedMps = s.playspaceMoveSpeed;
    cfg.turnSpeedDegPerSec = s.playspaceTurnSpeed;
    return cfg;
}

bool IsRinCastServiceAutoStart() {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE svc = OpenServiceW(scm, L"RinCastService", SERVICE_QUERY_CONFIG);
    bool autoStart = false;
    if (svc) {
        DWORD needed = 0;
        QueryServiceConfigW(svc, nullptr, 0, &needed);
        if (needed >= sizeof(QUERY_SERVICE_CONFIGW)) {
            std::vector<BYTE> buf(needed);
            auto* cfg = reinterpret_cast<QUERY_SERVICE_CONFIGW*>(buf.data());
            if (QueryServiceConfigW(svc, cfg, needed, &needed)) {
                autoStart = (cfg->dwStartType == SERVICE_AUTO_START);
            }
        }
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return autoStart;
}

bool SetStartWithWindows(bool enable) {
    const wchar_t* key = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
    if (enable) {
        const std::wstring exe = CurrentExePath();
        if (exe.empty()) return false;
        return RegWriteString(HKEY_CURRENT_USER, key, L"RinCast Streamer", L"\"" + exe + L"\" --minimized");
    }
    RegDeleteValue(HKEY_CURRENT_USER, key, L"RinCast Streamer");  // already gone is fine
    return true;
}

}  // namespace

App& App::Get() {
    static App app;
    return app;
}

std::string App::Version() const { return RINCAST_VERSION_STRING; }

bool App::Init() {
    timeBeginPeriod(1);
    SettingsStore::Get().Load(false);
    const Settings settings = SettingsStore::Get().Snapshot();
    g_recordLogs.store(settings.recordLogs, std::memory_order_relaxed);
    g_logLevel.store(logfilter::ClampDetail(settings.logLevel), std::memory_order_relaxed);
    g_logPath = DataDir() / L"logs" / L"streamer.log";
    if (settings.recordLogs) {
        PruneOldHmdLogs(g_logPath.parent_path(), 20);
        std::lock_guard lock(g_logFileMutex);
        OpenStreamerLogLocked(true);
    }
    rc::SetLogSink(FileLogSink);
    RC_LOGI("RinCast Streamer %s (%s) starting on %s (supervised=%d, captureHostConfigured=%d)", Version().c_str(),
            RINCAST_BUILD_ID, WindowsVersion().c_str(), int(m_supervised),
            int([&] {
                std::wstring p;
                uint8_t n[16]{};
                return input::GetCaptureHostConfig(p, n);
            }()));
    RC_LOGI("PC settings loaded: %s", PcSettingsForLog(settings).dump().c_str());
    if (!settings.recordLogs) RC_LOGI("Diagnostic log recording is disabled in settings");
    if (m_supervised || IsRinCastServiceAutoStart()) {
        // RinCastService owns autostart (reading startWithWindows from settings.json);
        // keep the per-user Run key cleared so it never races the service or bypasses false.
        SetStartWithWindows(false);
    } else {
        SetStartWithWindows(settings.startWithWindows);
    }
    ScanScreenshots();  // what the screenshot folder already holds (General page card)
    // Default devices a killed streamer left switched to the headset's.
    RunAsync([] { audio::RestoreDefaults(); });

    // GPU & encoder capabilities (the VR bridge device lives on the same adapter).
    if (!m_bridge.Start()) RC_LOGE("VR bridge failed to start");
#ifdef _WIN32
    auto adapter = PreferredAdapter();
    m_gpu = DescribeAdapter(adapter.Get());
    if (m_bridge.Device()) m_caps = ProbeEncoderCaps(m_bridge.Device(), m_gpu.vendorId);
#else
    m_gpu = DescribeGpu();
    m_caps = ProbeEncoderCaps(m_gpu.vendorId);
#endif
    RC_LOGI("GPU: %s (vendor=0x%04X, luid=%08lx:%08lx, vram=%lluMB), encoder %s (H.264 %d, HEVC %d, AV1 %d, 10-bit HEVC %d)",
            m_gpu.name.c_str(), unsigned(m_gpu.vendorId), static_cast<unsigned long>(m_gpu.luid.HighPart),
            static_cast<unsigned long>(m_gpu.luid.LowPart),
            static_cast<unsigned long long>(m_gpu.dedicatedVram) / (1024ull * 1024ull), m_caps.backend.c_str(),
            m_caps.h264, m_caps.hevc, m_caps.av1, m_caps.hevc10);

    m_bridge.SetHapticHandler([this](const rcvr::HapticEvent& e) {
        if (auto s = m_server.ActiveSession()) {
            rc::HapticsPayload p{};
            p.hand = uint8_t(e.hand);
            p.durationS = e.durationS;
            p.frequency = e.frequency;
            p.amplitude = e.amplitude;
            s->Connection()->Send(rc::PacketType::Haptics, &p, sizeof(p));
        }
    });

    m_server.SetApprovalCallback([this](const HelloInfo& hello) {
        json prompt{{"type", "approval"},
                    {"deviceId", hello.deviceId},
                    {"deviceName", rcs::HeadsetName(hello.model).empty() ? hello.deviceName : rcs::HeadsetName(hello.model)},
                    {"model", rcs::HeadsetName(hello.model).empty() ? hello.model : rcs::HeadsetName(hello.model)},
                    {"address", hello.address.IpString()}};
        {
            std::lock_guard lock(m_uiMutex);
            m_pendingApproval = prompt;
        }
        PushUi(prompt);
        if (ShowWindowRequest) ShowWindowRequest();
    });
    if (!m_server.Start()) {
        RC_LOGE("Could not open the stream socket");
        m_bridge.Stop();
        std::vector<AsyncTask> toJoin;
        {
            std::lock_guard lock(m_asyncMutex);
            m_shuttingDown = true;
            toJoin.swap(m_asyncThreads);
        }
        for (auto& task : toJoin) {
            if (task.thread.joinable()) task.thread.join();
        }
        timeEndPeriod(1);
        g_recordLogs.store(false, std::memory_order_relaxed);
        rc::SetLogSink(nullptr);
        CloseStreamerLog();
        return false;
    }
    m_oscEye.SetSessionActive(false);
    m_oscEye.SetCallback([this](const rc::GazePayload& g) {
        if (auto session = m_server.ActiveSession()) session->OnExternalGaze(g);
    });
    m_oscEye.ConfigureSources(BuildOscEyeSources(settings),
                              settings.externalEyeInvertX, settings.externalEyeInvertY,
                              settings.externalEyeOffsetX, settings.externalEyeOffsetY,
                              settings.externalEyeGainX, settings.externalEyeGainY);
    m_playspaceHotkey.SetDeltaCallback(
        [this](float dx, float dy, float dz, float dYawRad) {
            m_bridge.AddPlayspaceDelta(dx, dy, dz, dYawRad);
        },
        [this]() { return m_bridge.GetPlayspaceOffset().yawRad; });
    m_playspaceHotkey.Configure(BuildPlayspaceConfig(settings));
    m_cloud.Start(&m_server);
    steamvr::WatchForcedDriver();

    if (settings.autoRegisterSteamVrDriver && steamvr::SteamVrPath()) {
        RunAsync([] { steamvr::RegisterDriver(); });
    }
    return true;
}

void App::Shutdown() {
    std::vector<AsyncTask> toJoin;
    {
        std::lock_guard lock(m_asyncMutex);
        if (m_shuttingDown) return;
        m_shuttingDown = true;
        toJoin.swap(m_asyncThreads);
    }
    {
        // The level meter is the one thing that pushes to the UI on its own schedule.
        std::lock_guard lock(m_audioMeterMutex);
        m_audioMeterWanted = false;
        m_audioMeterStop.store(true, std::memory_order_relaxed);
        if (m_audioMeterThread.joinable()) m_audioMeterThread.join();
    }
    {
        std::lock_guard lock(m_uiMutex);
        m_uiSink = nullptr;
    }
    // Restore Windows default audio devices first so a tight service-stop timeout
    // never leaves the PC stranded on virtual streaming endpoints.
    audio::RestoreDefaults();
    m_playspaceHotkey.Stop();
    m_oscEye.Stop();
    m_cloud.Stop();
    // Stop active sessions (and their VrStream threads) before unmapping VrBridgeHost
    // shared memory and closing FrameEvent, so no VR thread dereferences unmapped memory.
    for (auto& task : toJoin) {
        if (task.thread.joinable()) task.thread.join();
    }
    m_bridge.SetHapticHandler(nullptr);
    m_server.Stop();
    m_bridge.SetSkipSharedReleaseOnStop(RetirePool::Global().Live() != 0);
    m_bridge.Stop();
    audio::RestoreDefaults();  // final sweep after sessions stop so no concurrent SwitchDefaults survives
    m_sleepPrevented = false;
    SetThreadExecutionState(ES_CONTINUOUS);
    timeEndPeriod(1);
    steamvr::StopForcedDriverWatch();
    RC_LOGI("RinCast Streamer stopped");
    g_recordLogs.store(false, std::memory_order_relaxed);
    rc::SetLogSink(nullptr);
    CloseStreamerLog();
}

void App::RunAsync(std::function<void()> fn) {
    struct JoinGuard {
        std::vector<std::thread> threads;
        ~JoinGuard() {
            for (auto& t : threads) {
                if (t.joinable()) t.join();
            }
        }
    } finished;
    std::lock_guard lock(m_asyncMutex);
    if (m_shuttingDown) return;
    for (auto it = m_asyncThreads.begin(); it != m_asyncThreads.end();) {
        if (it->done->load(std::memory_order_acquire)) {
            finished.threads.push_back(std::move(it->thread));
            it = m_asyncThreads.erase(it);
        } else {
            ++it;
        }
    }
    try {
        auto done = std::make_shared<std::atomic<bool>>(false);
        m_asyncThreads.reserve(m_asyncThreads.size() + 1);
        std::thread worker([fn = std::move(fn), done] {
            struct DoneGuard {
                std::shared_ptr<std::atomic<bool>> flag;
                ~DoneGuard() { flag->store(true, std::memory_order_release); }
            } guard{done};
            ScopedCoInit com;
            try {
                fn();
            } catch (const std::exception& e) {
                RC_LOGW("Async task failed: %s", e.what());
            } catch (...) {
                RC_LOGW("Async task failed: unknown exception");
            }
        });
        m_asyncThreads.push_back(AsyncTask{std::move(worker), std::move(done)});
    } catch (const std::exception& e) {
        RC_LOGW("Failed to start async task: %s", e.what());
    } catch (...) {
        RC_LOGW("Failed to start async task: unknown exception");
    }
}

void App::SetUiSink(UiSink sink) {
    std::lock_guard lock(m_uiMutex);
    m_uiSink = std::move(sink);
}

void App::PushUi(const json& message) {
    UiSink sink;
    {
        std::lock_guard lock(m_uiMutex);
        sink = m_uiSink;
    }
    if (sink) sink(message.dump());
}

// How often the Audio page's meters are read out: often enough for a meter to look live.
constexpr int kAudioMeterPeriodMs = 50;

void App::SetAudioMeterWanted(bool wanted) {
    {
        std::lock_guard lock(m_audioMeterMutex);
        m_audioMeterWanted = wanted;
    }
    UpdateAudioMeter();
}

bool App::ShuttingDown() {
    std::lock_guard lock(m_asyncMutex);
    return m_shuttingDown;
}

// Starts the read-out when the Audio page is open during a stream, and signals it to stop
// otherwise. Stopping is only signalled here, so a session ending never waits on it; the
// thread is joined when a new one is about to start, or at shutdown.
void App::UpdateAudioMeter() {
    std::lock_guard lock(m_audioMeterMutex);
    const bool run = m_audioMeterWanted && m_streaming.load(std::memory_order_relaxed) && !ShuttingDown();
    const bool running = m_audioMeterThread.joinable() && !m_audioMeterStop.load(std::memory_order_relaxed);
    if (run == running) return;
    if (!run) {
        m_audioMeterStop.store(true, std::memory_order_relaxed);
        return;
    }
    if (m_audioMeterThread.joinable()) m_audioMeterThread.join();
    m_audioMeterStop.store(false, std::memory_order_relaxed);
    try {
        m_audioMeterThread = std::thread([this] { AudioMeterLoop(); });
    } catch (const std::exception& e) {
        RC_LOGW("Failed to start the audio level meter thread: %s", e.what());
    }
}

void App::AudioMeterLoop() {
    // Measuring is switched on here and off on the way out, so the audio threads never
    // measure without a reader.
    audio::MeterNeedle speaker, mic;
    const int64_t startedNs = rc::NowNs();
    audio::SetLevelMetersEnabled(true);
    RC_LOGI("Audio levels: the Audio page opened the live meters (read out every %d ms)", kAudioMeterPeriodMs);
    int64_t lastNs = rc::NowNs();
    while (!m_audioMeterStop.load(std::memory_order_relaxed)) {
        rc::SleepMs(kAudioMeterPeriodMs);
        if (m_audioMeterStop.load(std::memory_order_relaxed)) break;
        const int64_t nowNs = rc::NowNs();
        const float dtNs = float(std::max(0LL, nowNs - lastNs));
        lastNs = nowNs;
        PushUi({{"type", "audioLevel"},
                {"speaker", speaker.Step(audio::TakeSpeakerPeak(), dtNs)},
                {"mic", mic.Step(audio::TakeMicPeak(), dtNs)}});
    }
    audio::SetLevelMetersEnabled(false);
    audio::ResetLevelMeters();
    RC_LOGI("Audio levels: live meters closed after %.1f s", double(rc::NowNs() - startedNs) / 1e9);
}

void App::OnSessionStarted(ClientSession* session) {
    m_streaming = true;
    UpdateAudioMeter();
    m_oscEye.SetSessionActive(true);
    // A19 audit #13: the PC answered the approval prompt, but the wearer was still
    // showing "waiting for approval" with no idea the PC had clicked. The asking
    // device has no session of its own until now, so the answer goes out on the one
    // that just started. (A denial has no session at all - the headset already shows
    // the Reject's "declined" text on its next Hello.)
    bool approved = false;
    {
        std::lock_guard lock(m_uiMutex);
        approved = m_approvedNotice.erase(session->DeviceId()) > 0;
    }
    if (approved)
        session->SendControl({{"type", rc::msg::kNotice},
                              {"level", "info"},
                              {"key", "notice.pcAllowedConnect"},
                              {"text", "This PC allowed the headset to connect."}});
    bool remember = true;
    {
        std::lock_guard lock(m_uiMutex);
        remember = m_noRemember.erase(session->DeviceId()) == 0;
    }
    if (remember && !SettingsStore::Get().Update([&](Settings& s) {
            const int64_t now = std::time(nullptr);
            for (auto& d : s.trustedDevices) {
                if (d.id == session->DeviceId()) {
                    d.lastSeen = now;
                    d.name = session->DisplayName();
                    if (!session->DeviceKey().empty()) d.publicKey = session->DeviceKey();
                    return;
                }
            }
            // Approved locally (or via the account): remember it.
            s.trustedDevices.push_back({session->DeviceId(), session->DisplayName(), session->Model(), now, now, session->DeviceKey()});
        })) {
        RC_LOGW("Failed to remember trusted device; proceeding with live session UI state");
    }
    {
        std::lock_guard lock(m_uiMutex);
        m_pendingApproval = nullptr;
    }
    PushUi({{"type", "session"}, {"connected", true}, {"deviceName", session->DisplayName()}});
    if (SettingsStore::Get().Snapshot().preventSleep) KeepAwake(true);
}

void App::OnSessionEnded(ClientSession* session, const std::string& reason) {
    m_streaming = false;
    UpdateAudioMeter();
    m_oscEye.SetSessionActive(false);
    FaceShare::Get().Clear();
    PushUi({{"type", "session"}, {"connected", false}, {"reason", reason}, {"deviceName", session->DisplayName()}});
    KeepAwake(false);
}

void App::OnVrStateChanged(const std::string& state, const std::string& producer, const std::string& app) {
    PushUi({{"type", "vrState"}, {"state", state}, {"producer", producer}, {"app", app}});
}

json App::SettingsForUi() {
    static std::mutex snapshotMutex;
    static uint64_t revision = 0;
    std::lock_guard lock(snapshotMutex);
    auto session = m_server.ActiveSession();
    json out = session ? session->SyncedSettingsForUi() : SettingsStore::Get().Snapshot().ToJson(true);
    // WebView snapshots can finish delivery out of order; this number never goes on the headset wire.
    out["_revision"] = ++revision;
    return out;
}

json App::ScreenshotsJson() const {
    std::lock_guard lock(m_screenshotsMutex);
    json items = json::array();
    for (const auto& e : m_screenshots) items.push_back({{"name", e.name}, {"path", e.path}});
    return items;
}

// What the folder already holds, newest first: the card survives streamer restarts.
void App::ScanScreenshots() {
    namespace fs = std::filesystem;
    const std::string dir = SettingsStore::Get().Snapshot().screenshotDir;
    std::error_code ec;
    if (dir.empty() || !fs::exists(dir, ec)) return;
    std::vector<ScreenshotEntry> found;
    for (const auto& e : fs::directory_iterator(dir, ec)) {
        if (!e.is_regular_file(ec)) continue;
        std::string ext = e.path().extension().string();
        std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
        if (ext != ".jpg" && ext != ".jpeg" && ext != ".png") continue;
        found.push_back({e.path().filename().string(), e.path().string(),
                         int64_t(fs::last_write_time(e.path(), ec).time_since_epoch().count())});
    }
    std::sort(found.begin(), found.end(), [](const ScreenshotEntry& a, const ScreenshotEntry& b) { return a.when > b.when; });
    if (found.size() > 8) found.resize(8);
    std::lock_guard lock(m_screenshotsMutex);
    m_screenshots = std::move(found);
}

void App::AddScreenshot(const std::string& path) {
    namespace fs = std::filesystem;
    std::error_code ec;
    std::string ext = fs::path(path).extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
    if (ext != ".jpg" && ext != ".jpeg" && ext != ".png") return;
    ScreenshotEntry e{fs::path(path).filename().string(), path,
                      int64_t(fs::last_write_time(path, ec).time_since_epoch().count())};
    {
        std::lock_guard lock(m_screenshotsMutex);
        m_screenshots.insert(m_screenshots.begin(), std::move(e));
        while (m_screenshots.size() > 8) m_screenshots.pop_back();
    }
    PushUi({{"type", "screenshots"}, {"items", ScreenshotsJson()}});
}

json App::StateJson() {
    const Settings s = SettingsStore::Get().Snapshot();
    const auto drv = audio::QueryDriver(audio::DeviceSet::RinCast);
    const auto steam = audio::QueryDriver(audio::DeviceSet::Steam);
    const auto route = audio::ResolveRoute(s.audioDevices);
    const auto svr = steamvr::SteamVrPath();
    json vpnAddresses = json::array();
    for (const auto& itf : rc::ListInterfaces())
        if (itf.isVpn) vpnAddresses.push_back({{"name", itf.name}, {"address", rc::NetAddress{itf.ip, 0}.IpString()}});
    json state{
        {"type", "state"},
        {"version", Version()},
        {"supervised", m_supervised},
        {"downloadUrl", rc::kDownloadUrl},
        {"downloadSite", rc::kDownloadSite},
        {"settings", SettingsForUi()},
        {"screenshots", ScreenshotsJson()},
        {"cloud", m_cloud.StatusJson()},
        {"system",
         {{"gpu", m_gpu.name},
          {"os", WindowsVersion()},
          {"encoder",
           {{"backend", m_caps.backend}, {"h264", m_caps.h264}, {"hevc", m_caps.hevc}, {"av1", m_caps.av1},
            {"hevc10", m_caps.hevc10}, {"hwFallback", m_caps.hwFallback}, {"vendorFallback", m_caps.vendorFallback},
            {"hevcRpi", m_caps.hevcRpi}, {"av1Rpi", m_caps.av1Rpi}}},
          {"steamvr",
           {{"installed", svr.has_value()}, {"running", steamvr::IsRunning()},
            {"driverRegistered", steamvr::IsDriverRegistered()}}},
          {"openxr",
           {{"rincastAvailable", openxr::IsRinCastAvailable()}, {"rincastActive", openxr::IsRinCastActive()}, {"steamvrActive", openxr::IsSteamVrActive()},
            {"active", Narrow(openxr::ActiveRuntime())}}},
          {"audioDriver",
           {{"speaker", drv.speaker}, {"microphone", drv.microphone}, {"microphoneFeed", drv.microphoneFeed},
            {"steam", {{"speaker", steam.speaker}, {"microphone", steam.microphone && steam.microphoneFeed},
                       {"packages", audio::SteamDriverPackagesPresent()}, {"supported", audio::SteamDevicesSupported()}}},
            {"active", {{"speaker", route.speakerSet}, {"microphone", route.micSet}}}}},
          {"addresses", m_cloud.LanAddresses()},
          {"vpnAddresses", vpnAddresses},
          {"firewall", FirewallJson()},
          {"elevated", IsElevated()},
          {"captureHostConnected", input::IsCaptureHostConnected()},
          {"inputBlocked", input::InputBlocked()},
          {"port", m_server.Port()}}},
    };
    if (auto session = m_server.ActiveSession()) {
        state["session"] = session->StatusJson();
    } else {
        state["session"] = nullptr;
    }
    std::lock_guard lock(m_uiMutex);
    state["pendingApproval"] = m_pendingApproval;
    const OscEyeStatus osc = m_oscEye.Status();
    state["oscEye"] = {{"enabled", osc.enabled},
                       {"listening", osc.listening},
                       {"active", osc.active},
                       {"port", osc.port},
                       {"bindError", osc.bindError},
                       {"rateHz", osc.rateHz},
                       {"lastNormX", osc.lastNormX},
                       {"lastNormY", osc.lastNormY},
                       {"lastAddress", osc.lastAddress},
                       {"unrecognizedPackets", osc.unrecognizedPackets},
                       {"sources", OscEyeSourcesStatusJson(m_oscEye.SourceStatuses())}};
    return state;
}

// A network can change at any time, and with it what the firewall applies.
void App::CheckFirewall() {
    if (m_firewallChecking.exchange(true)) return;
    RunAsync([this] {
        struct CheckingGuard {
            std::atomic<bool>& flag;
            ~CheckingGuard() { flag.store(false, std::memory_order_release); }
        } guard{m_firewallChecking};
        const std::wstring exe = CurrentExePath();
        if (exe.empty()) return;
        const firewall::Status now = firewall::Query(exe);
        json before;
        json after;
        {
            std::lock_guard lock(m_firewallMutex);
            before = FirewallStatusToJson(m_firewall);
            m_firewall = now;
            after = FirewallStatusToJson(m_firewall);
        }
        if (after != before) PushUi({{"type", "firewall"}, {"firewall", after}});
    });
}

json App::FirewallJson() {
    std::lock_guard lock(m_firewallMutex);
    return FirewallStatusToJson(m_firewall);
}

void App::Tick() {
    static int captureHostCheckTicks = 0;
    if (!input::IsCaptureHostConnected() && captureHostCheckTicks-- <= 0) {
        captureHostCheckTicks = 5;
        input::TryConfigureCaptureHostFromDisk(m_supervised);
    }
    const bool blocked = input::InputBlocked();
    if (blocked != m_lastInputBlocked) {
        m_lastInputBlocked = blocked;
        PushUi({{"type", "inputState"}, {"blocked", blocked}});
    }
    // The service that lets RinCast control administrator windows comes and goes on its own
    // schedule (App::Tick retries above): the home page's note about it must follow.
    const bool captureHost = input::IsCaptureHostConnected();
    if (captureHost != m_lastCaptureHostConnected) {
        m_lastCaptureHostConnected = captureHost;
        PushUi({{"type", "captureHost"}, {"connected", captureHost}});
    }
    if (m_firewallTicks-- <= 0) {
        m_firewallTicks = 10;
        CheckFirewall();
    }
    // The headset gave up while the prompt was open: nothing is left to answer.
    std::string asking;
    {
        std::lock_guard lock(m_uiMutex);
        if (m_pendingApproval.is_object()) asking = m_pendingApproval.value("deviceId", "");
    }
    if (!asking.empty() && !m_server.StillAsking(asking, 10'000'000'000LL)) {
        {
            std::lock_guard lock(m_uiMutex);
            m_pendingApproval = nullptr;
            m_approvedNotice.erase(asking);  // nobody will start a session for it (A19 #13)
            m_noRemember.erase(asking);
        }
        PushUi({{"type", "approvalEnded"}});
    }
    bool wantPreventSleep = false;
    if (auto session = m_server.ActiveSession()) {
        PushUi({{"type", "stats"}, {"session", session->StatusJson()}});
        wantPreventSleep = SettingsStore::Get().Snapshot().preventSleep;
    }
    if (wantPreventSleep) {
        SetThreadExecutionState(ES_CONTINUOUS | ES_SYSTEM_REQUIRED | ES_DISPLAY_REQUIRED);
        m_sleepPrevented = true;
    } else if (m_sleepPrevented) {
        SetThreadExecutionState(ES_CONTINUOUS);
        m_sleepPrevented = false;
    }
    m_oscEye.SetSessionActive(m_server.ActiveSession() != nullptr);
    const OscEyeStatus osc = m_oscEye.Status();
    if (osc.enabled) {
        PushUi({{"type", "oscEye"},
                {"oscEye",
                 {{"enabled", osc.enabled},
                  {"listening", osc.listening},
                  {"active", osc.active},
                  {"port", osc.port},
                  {"bindError", osc.bindError},
                  {"rateHz", osc.rateHz},
                  {"lastNormX", osc.lastNormX},
                  {"lastNormY", osc.lastNormY},
                  {"lastAddress", osc.lastAddress},
                  {"unrecognizedPackets", osc.unrecognizedPackets},
                  {"sources", OscEyeSourcesStatusJson(m_oscEye.SourceStatuses())}}}});
    }
}

std::string App::ApplySettingSideEffects(const json& changed) {
    std::string error;
    if (changed.contains("startWithWindows") && changed["startWithWindows"].is_boolean()) {
        if (m_supervised || IsRinCastServiceAutoStart()) {
            // Persisted settings.json governs RinCastService; keep HKCU\Run absent.
            SetStartWithWindows(false);
        } else {
            const bool requested = changed["startWithWindows"].get<bool>();
            if (!SetStartWithWindows(requested)) {
                error = "Windows didn't accept this change.";
                if (!SettingsStore::Get().Update([requested](Settings& s) {
                        if (s.startWithWindows == requested) s.startWithWindows = !requested;
                    })) {
                    RC_LOGW("Failed to roll back startWithWindows setting");
                    return "Windows didn't accept this change, and the setting could not be restored.";
                }
            }
        }
    }
    if (changed.contains("pcName") || changed.contains("allowRemote") || changed.contains("cloudUrl")) m_cloud.Wake();
    if (changed.contains("playspaceEnabled") || changed.contains("playspaceModifier") ||
        changed.contains("playspaceMoveSpeed") || changed.contains("playspaceTurnSpeed")) {
        m_playspaceHotkey.Configure(BuildPlayspaceConfig(SettingsStore::Get().Snapshot()));
    }
    const bool oscTransportChanged = changed.contains("externalEyeTracking") || changed.contains("externalEyeOscPort") ||
                                     changed.contains("oscEyeSources");
    const bool oscCalChanged = changed.contains("externalEyeInvertX") || changed.contains("externalEyeInvertY") ||
                               changed.contains("externalEyeOffsetX") || changed.contains("externalEyeOffsetY") ||
                               changed.contains("externalEyeGainX") || changed.contains("externalEyeGainY");
    if (oscTransportChanged || oscCalChanged) {
        const Settings s = SettingsStore::Get().Snapshot();
        if (oscTransportChanged) {
            m_oscEye.ConfigureSources(BuildOscEyeSources(s), s.externalEyeInvertX, s.externalEyeInvertY,
                                      s.externalEyeOffsetX, s.externalEyeOffsetY,
                                      s.externalEyeGainX, s.externalEyeGainY);
        } else {
            m_oscEye.UpdateCalibration(s.externalEyeInvertX, s.externalEyeInvertY,
                                       s.externalEyeOffsetX, s.externalEyeOffsetY,
                                       s.externalEyeGainX, s.externalEyeGainY);
        }
        const OscEyeStatus osc = m_oscEye.Status();
        PushUi({{"type", "oscEye"},
                {"oscEye",
                 {{"enabled", osc.enabled},
                  {"listening", osc.listening},
                  {"active", osc.active},
                  {"port", osc.port},
                  {"bindError", osc.bindError},
                  {"rateHz", osc.rateHz},
                  {"lastNormX", osc.lastNormX},
                  {"lastNormY", osc.lastNormY},
                  {"lastAddress", osc.lastAddress},
                  {"unrecognizedPackets", osc.unrecognizedPackets},
                  {"sources", OscEyeSourcesStatusJson(m_oscEye.SourceStatuses())}}}});
    }
    if (changed.contains("controllerMode"))
        m_bridge.SetTouchControllers(SettingsStore::Get().Snapshot().controllerMode == "touch");
    if (changed.contains("screenshotDir")) ScanScreenshots();
    if (auto session = m_server.ActiveSession()) {
        session->OnSettingsChanged(changed);
        // PC 视频参数在建流时读取；复用 session worker，只重建已有流。
        // 同一批设置只排入一次重建，避免 profile 与其他视频键重复触发。
        if (changed.contains("streamProfile") || changed.contains("codec") || changed.contains("tenBit") ||
            changed.contains("vrBitrateMbps") || changed.contains("pcBitrateWins") ||
            changed.contains("desktopBitrateMbps") || changed.contains("adaptiveBitrate") ||
            changed.contains("videoPacingMode") || changed.contains("qualityProfileCbr") ||
            changed.contains("fillMode") ||
            changed.contains("fecPercent") ||
            changed.contains("foveatedEncoding") || changed.contains("foveaSize") ||
            changed.contains("foveaPeriphery") || changed.contains("externalEyeTracking") ||
            changed.contains("adaptiveQuantization") ||
            changed.contains("vrSlicedEncoding") ||
            changed.contains("twoPassEncoding") || changed.contains("encodeScalePct") ||
            changed.contains("l7Autoscale") ||
            changed.contains("desktopMaxHeight") || changed.contains("desktopFps"))
            session->OnStreamProfileChanged();
    }
    // Log detail is a PC-local key: not in the rebuild condition above (nothing about the
    // picture changes) and not a synced setting, so there is no ownership to move. The
    // g_logLevel store lives in the setSettings handler next to g_recordLogs - before this
    // function runs - so the double-failure early return above can never skip it. The headset
    // learns the value through `session->OnSettingsChanged(changed)` (just above) -> coalescing
    // "_serverInfo" -> ClientSession::SendServerInfo -> SendLogControl (rc::msg::kLogControl).
    // No log line of its own here: LogPcSettingsDiff already says "PC setting changed:
    // logLevel = 1 -> 0", which is on the minimal tier's milestone whitelist.
    return error;
}

void App::HandleUiMessage(const std::string& text) {
    json m;
    try {
        m = json::parse(text);
    } catch (...) {
        return;
    }
    if (!m.is_object()) return;
    const std::string type =
        (m.contains("type") && m["type"].is_string()) ? m["type"].get<std::string>() : "";
    const std::string requestId =
        (m.contains("requestId") && m["requestId"].is_string()) ? m["requestId"].get<std::string>() : "";
    auto reply = [this, requestId](json payload) {
        payload["type"] = "reply";
        payload["requestId"] = requestId;
        PushUi(payload);
    };
    try {

    if (type == "getState") {
        json s = StateJson();
        s["requestId"] = requestId;
        PushUi(s);
    } else if (type == "setSettings") {
        json changes;
        try {
            if (m.contains("settings") && !m["settings"].is_object())
                throw std::invalid_argument("settings must be an object");
            changes = NormalizePcSettingsChanges(m.value("settings", json::object()));
            if (auto session = m_server.ActiveSession()) session->OwnSyncedSettings(changes);
            else {
                if (!SettingsStore::Get().Update([&](Settings& s) { ApplyPcSettingsEdit(s, changes); }))
                    throw std::runtime_error("Failed to save settings");
            }
        } catch (const std::exception& e) {
            reply({{"ok", false}, {"error", e.what()}, {"settings", SettingsForUi()}});
            return;
        }
        if (changes.contains("recordLogs") && changes["recordLogs"].is_boolean() && changes["recordLogs"].get<bool>())
            g_recordLogs.store(true, std::memory_order_relaxed);
        const bool rec = SettingsStore::Get().Snapshot().recordLogs;
        g_recordLogs.store(rec, std::memory_order_relaxed);
        if (!rec) CloseStreamerLog();
        // Truly symmetric with g_recordLogs above: publish the PERSISTED value (not the request
        // value) before ApplySettingSideEffects, so its rare double-failure early return cannot
        // leave settings.json, the headset and this sink on different tiers, and a JSON float or
        // string that FromJson swallows cannot skip the publish (review P2-5 + round-2 P2-c).
        g_logLevel.store(logfilter::ClampDetail(SettingsStore::Get().Snapshot().logLevel),
                         std::memory_order_relaxed);
        const std::string error = ApplySettingSideEffects(changes);
        // Same overlay as StateJson: headset-owned keys must not snap back to the
        // PC's saved values just because the user toggled an unrelated setting.
        reply({{"ok", error.empty()}, {"error", error}, {"settings", SettingsForUi()}});
    } else if (type == "autoscaleReset") {
        // ROUND19 T3: the user's manual reset - the ladder's only way back to 100 %.
        if (auto session = m_server.ActiveSession()) {
            session->ResetAutoscale();
            reply({{"ok", true}});
        } else {
            reply({{"ok", false}, {"error", "no active session"}});
        }
    } else if (type == "approve" || type == "deny") {
        const std::string id = m.value("deviceId", "");
        // A19 audit #13: the headset learns the result through the session that
        // starts right after an approval (see OnSessionStarted). Mark it before the
        // approval opens the door, so the session cannot race us. A denial keeps no
        // session to talk on - the headset already shows the Reject's "declined"
        // text on its next Hello, so nothing is sent for it here.
        const bool remember = m.value("remember", true);
        {
            std::lock_guard lock(m_uiMutex);
            if (type == "approve") {
                m_approvedNotice.insert(id);
                if (!remember) m_noRemember.insert(id);
                else m_noRemember.erase(id);
            }
            m_pendingApproval = nullptr;
        }
        if (type == "approve")
            m_server.Approve(id, remember);
        else
            m_server.Deny(id);
    } else if (type == "disconnect") {
        RunAsync([this] { m_server.DisconnectActive("disconnected_by_pc"); });
    } else if (type == "removeTrusted") {
        const std::string id = m.value("deviceId", "");
        if (!SettingsStore::Get().Update([&](Settings& s) {
                std::erase_if(s.trustedDevices, [&](const TrustedDevice& d) { return d.id == id; });
            })) {
            reply({{"ok", false}, {"error", "Failed to save settings"}});
            return;
        }
        reply({{"ok", true}});
    } else if (type == "signIn" || type == "register") {
        const std::string email = m.value("email", ""), password = m.value("password", ""), name = m.value("name", "");
        RunAsync([this, reply, type, email, password, name] {
            const std::string err =
                type == "signIn" ? m_cloud.SignIn(email, password) : m_cloud.Register(name, email, password);
            reply({{"ok", err.empty()}, {"error", err}, {"cloud", m_cloud.StatusJson()}});
        });
    } else if (type == "signOut") {
        RunAsync([this, reply] {
            m_cloud.SignOut();
            reply({{"ok", true}, {"cloud", m_cloud.StatusJson()}});
        });
    } else if (type == "approveCode") {
        const std::string code = m.value("code", "");
        RunAsync([this, reply, code] {
            const std::string err = m_cloud.ApproveHeadsetCode(code);
            reply({{"ok", err.empty()}, {"error", err}});
        });
    } else if (type == "installSteamAudio" || type == "installSteam") {
        // Steam's devices and Steam itself come under Valve's terms, which the user
        // accepts on the Audio page first. Not only a disabled button: checked here too.
        if (!m.value("acceptSteamTerms", false)) {
            reply({{"ok", false}, {"error", "audio.termsRequired"}});
            return;
        }
        if (type == "installSteam") {
            RunAsync([=] {
                const auto r = audio::DownloadAndStartSteamSetup();
                reply({{"ok", r.error.empty()}, {"error", r.error}, {"code", r.code}});
            });
            return;
        }
        if (m_installingSteamAudio.exchange(true)) {
            reply({{"ok", false}, {"error", "audio.installBusy"}});
            return;
        }
        RunAsync([=, this] {
            const auto r = audio::InstallSteamDevices();
            bool ready = false;
            if (r.installed) {
                // Device installation can finish before WASAPI publishes the endpoints.
                for (int i = 0; i < 20; ++i) {
                    const auto status = audio::QueryDriver(audio::DeviceSet::Steam);
                    ready = status.speaker && status.microphone && status.microphoneFeed;
                    if (ready) break;
                    rc::SleepMs(500);
                }
            }
            m_installingSteamAudio = false;
            reply({{"ok", ready}, {"error", r.error}, {"code", r.code}});
        });
    } else if (type == "registerSteamVrDriver") {
        RunAsync([reply] { reply({{"ok", steamvr::RegisterDriver()}}); });
    } else if (type == "setOpenXrRuntime") {
        const std::string runtime = m.value("runtime", "steamvr");
        if (runtime != "rincast" && runtime != "steamvr") {
            reply({{"ok", false}, {"error", "Unsupported OpenXR runtime"}});
            return;
        }
        RunAsync([reply, runtime] {
            std::string previous;
            if (!SettingsStore::Get().Update([&](Settings& s) {
                    previous = s.openxrRuntime;
                    s.openxrRuntime = runtime;
                })) {
                reply({{"ok", false}, {"error", "Failed to save settings"}});
                return;
            }
            if (!openxr::SetActiveRuntime(runtime)) {
                const bool restored = SettingsStore::Get().Update([&](Settings& s) {
                    if (s.openxrRuntime == runtime) s.openxrRuntime = previous;
                });
                reply({{"ok", false}, {"error", restored ? "Windows didn't accept this runtime."
                                                          : "Windows didn't accept this runtime, and the setting could not be restored."}});
                return;
            }
            reply({{"ok", true}});
        });
    } else if (type == "setFirewall") {
        const bool allowPublic = m.value("allowPublic", false);
        RunAsync([this, reply, allowPublic] {
            const std::wstring exe = CurrentExePath();
            if (exe.empty()) {
                reply({{"ok", false}});
                return;
            }
            firewall::Set(exe, allowPublic);
            // What counts is what Windows says now, not what was asked for.
            const firewall::Status now = firewall::Query(exe);
            {
                std::lock_guard lock(m_firewallMutex);
                m_firewall = now;
            }
            reply({{"ok", now.otherNetworksOpen && now.publicAllowed == allowPublic}});
        });
    } else if (type == "allowUsbCable") {
        std::string adapter;
        {
            std::lock_guard lock(m_firewallMutex);
            adapter = m_firewall.usbAdapter;
        }
        RunAsync([this, reply, adapter] {
            const std::wstring exe = CurrentExePath();
            if (exe.empty()) {
                reply({{"ok", false}});
                return;
            }
            firewall::AllowUsbAdapter(exe, adapter);
            const firewall::Status now = firewall::Query(exe);
            {
                std::lock_guard lock(m_firewallMutex);
                m_firewall = now;
            }
            reply({{"ok", now.usbOpen}});
        });
    } else if (type == "launchSteamVR") {
        if (IsRunningAsSystem()) {
            RC_LOGW("Refusing launchSteamVR under SYSTEM context");
            return;
        }
        RunAsync([] { steamvr::Launch(); });
    } else if (type == "restartSteamVR") {
        if (IsRunningAsSystem()) {
            RC_LOGW("Refusing restartSteamVR under SYSTEM context");
            return;
        }
        RunAsync([] { steamvr::Restart(); });
    } else if (type == "openLogs") {
        if (IsRunningAsSystem()) {
            RC_LOGW("Refusing openLogs under SYSTEM context");
            return;
        }
        std::error_code ec;
        const auto logDir = DataDir() / L"logs";
        std::filesystem::create_directories(logDir, ec);
        ShellExecuteW(nullptr, L"open", logDir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    } else if (type == "openUrl") {
        if (IsRunningAsSystem()) {
            RC_LOGW("Refusing openUrl under SYSTEM context");
            return;
        }
        const std::string url = m.value("url", "");
        // R11 A11-02: every out-of-webview link is https (SteamVR store page, kDownloadUrl);
        // keep plain http out of ShellExecuteW.
        if (RcIsHttpsUrlWithHost(url))
            ShellExecuteW(nullptr, L"open", Widen(url).c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        else
            RC_LOGW("Refusing openUrl without an https:// prefix");
    } else if (type == "resetPlayspaceOffset") {
        m_bridge.ResetPlayspaceOffset();
        reply({{"ok", true}});
    } else if (type == "setAudioMeter") {
        SetAudioMeterWanted(m.contains("on") && m["on"].is_boolean() && m["on"].get<bool>());
    } else if (type == "openPath") {
        const std::string path = m.value("path", "");
        std::error_code ec;
        if (!path.empty() && std::filesystem::exists(path, ec)) OpenExternal(path);
    } else if (type == "openScreenshots") {
        // The folder may be empty (the default) or not made yet; show it either way.
        std::string dir = SettingsStore::Get().Snapshot().screenshotDir;
        if (dir.empty()) dir = DefaultScreenshotDir();
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        OpenExternal(dir);
    } else if (type == "pickFolder") {
        // On the UI thread: the dialog is modal to the main window and pumps its own
        // messages, so the stream and the UI underneath it keep going.
        reply({{"ok", true}, {"path", FolderPicker ? FolderPicker(m.value("start", "")) : ""}});
    }
    } catch (const std::exception& e) {
        RC_LOGW("Unhandled UI message error (%s): %s", type.c_str(), e.what());
        if (!requestId.empty()) reply({{"ok", false}, {"error", e.what()}});
    } catch (...) {
        RC_LOGW("Unhandled UI message error (%s)", type.c_str());
        if (!requestId.empty()) reply({{"ok", false}, {"error", "Internal UI handler error"}});
    }
}

}  // namespace rcs
