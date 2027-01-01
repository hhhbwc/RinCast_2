// Offline tests compiling and exercising REAL PC streamer production TUs:
//   pc/streamer/src/settings.cpp
//   pc/streamer/src/util.cpp
//   pc/streamer/src/vr/vr_bridge_host.cpp
//   pc/streamer/src/gpu.cpp
//   pc/streamer/src/encode/color_convert.cpp
//   pc/streamer/src/stream/foveator.cpp
//   pc/streamer/src/stream/video_sender.cpp
//
// All stateful resources (RINCAST_DATA_DIR and rcvr::BridgeNames) are strictly isolated per
// test process so this binary NEVER touches live %LOCALAPPDATA%\RinCast or Local\RinCastVRBridge.v1.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <tlhelp32.h>
#include "audio/mic_volume_policy.h"
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dxgi1_4.h>
#include <wrl/client.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <future>
#include <memory>
#include <stdexcept>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

// ---------------------------------------------------------------------------
// ROUND15 seam, part 1 of 2: parse net/stream_server.h with `private` mapped to
// `public` so the nonce test below can drive StreamServer::HandleHello (the
// Hello nonce-length rejection) directly. It has to happen HERE: the project
// includes below pull stream_server.h in cleanly (stream/stream_config.h ->
// session/client_session.h -> net/stream_server.h), and #pragma once would skip
// any later hacked include. stream_server.h's own include closure is parsed
// cleanly first, so the access hack applies to stream_server.h alone - no STL,
// no nlohmann::json and no other project header is ever parsed with `private`
// redefined. No other TU of this binary sees StreamServer, so there is no
// layout/ODR hazard inside this executable; the production TU itself plus its
// link-only stubs follow at the end of the include block (part 2 of 2).
#include <condition_variable>
#include <deque>
#include <exception>
#include <functional>
#include <shared_mutex>
#include <utility>

#include "rc/crypto.h"
#include "rc/socket.h"
#include "util.h"
#include "net/teardown_queue.h"

#define private public
#include "net/stream_server.h"
#undef private

#include "encode/color_convert.h"
#include "encode/encode_time_budget.h"
#include "encode/encoder.h"
#include "audio/level_meter.h"
#include "input/ime_state.h"
#include "input/input_injector.h"
#include "input/queue_freshness.h"
#include "net/http.h"
#include "net/port_mapper.h"
#include "games/game_library.h"
#include "capture/monitors.h"
#include "capture/desktop_capture.h"
#include "capture/pq10_tonemap.h"
#include "vr/steamvr.h"
#include "vr/face_share.h"
#include "vr/osc_eye_receiver.h"
#include "osc_eye_hotplug_tests.h"
#include "gpu.h"
#include "https_url.h"
#include "nlohmann/json.hpp"
#include "rc/audio_codec.h"
#include "rc/connection.h"
#include "rc/crypto.h"
#include "rc/fovea_placement.h"
#include "rc/log_text.h"
#include "rc/mic_denoise.h"
#include "rc/audio_resampler.h"
#include "rc/audio_aec_tests.h"
#include "rc/mic_redundancy.h"
#include "rc/platform.h"
#include "rc/protocol.h"
#include "rc/socket.h"
#include "rc/video_transport.h"
#include "settings.h"
#include "stream/foveator.h"
#include "stream/stream_config.h"
#include "stream/video_sender.h"
#include "stream/vr_diag_math.h"
#include "stream/vr_device_gate.h"
#include "util.h"
#include "util_log_filter.h"  // the three log-detail tiers behind Settings::logLevel
#include "vr/vr_bridge_host.h"
#include "vr/playspace_hotkey.h"
#include "vr_bridge.h"
#include "layer_reproj.h"
#include "driver_timing.h"
#include "pipe_reconnect_policy.h"
#include "net/teardown_queue.h"
#include "stream/desktop_stream.h"

using Microsoft::WRL::ComPtr;

// ---------------------------------------------------------------------------
// ROUND15 seam, part 2 of 2 (the access seam sits at the top of this file,
// before the first project include): the Hello nonce-length rejection lives in
// StreamServer's private HandleHello (pc/streamer/src/net/stream_server.cpp), a
// TU this target does not compile. To make the test below exercise the real
// production line - and fail when anyone loosens the 64-byte bound - that TU is
// compiled into this binary here, with link-only stubs for the symbols it
// references whose .cpp files belong to the streamer executable alone (App,
// ClientSession, ImeWatcher::Stop). None of the stub bodies ever runs in these
// tests: HandleHello is driven directly on a never-started server, whose socket
// is unbound (SendTo on it simply returns false), and every path the tests take
// returns before a session or an App call.
#include "net/stream_server.cpp"  // NOLINT: the real production TU, see the note above

namespace rcs {

// Link-only stubs (see the ROUND15 seam note above). The nonce tests never
// reach any of these bodies; they only satisfy the linker for the parts of
// stream_server.cpp that this target does not build.
App& App::Get() {
    // Never constructed, never destroyed, never dereferenced by these tests.
    alignas(App) static unsigned char storage[sizeof(App)];
    return reinterpret_cast<App&>(storage);
}
std::string App::Version() const { return "0.0.0-streamer-tests"; }
void App::OnSessionStarted(ClientSession*) {}
void App::OnSessionEnded(ClientSession*, const std::string&) {}

ClientSession::ClientSession(std::unique_ptr<rc::Connection>, const HelloInfo&, std::string,
                             std::vector<uint8_t>, bool, bool, std::shared_ptr<rc::UdpSocket>) {}
ClientSession::~ClientSession() {}
void ClientSession::Start() {}
void ClientSession::Close(const std::string&) {}
void ClientSession::HandleDatagram(const uint8_t*, size_t, const rc::NetAddress&) {}
void ClientSession::Tick(int64_t) {}

// ~ImeWatcher (inline in input/ime_state.h) calls Stop(); ime_state.cpp is not
// in this target. Only reached through ~ClientSession, which never runs here.
namespace input {
void ImeWatcher::Stop() {}
}  // namespace input

}  // namespace rcs

namespace {

std::atomic<int> g_failures{0};

#define CHECK(cond)                                                              \
    do {                                                                         \
        if (!(cond)) {                                                           \
            std::printf("FAIL %s:%d: %s\n", __func__, __LINE__, #cond);          \
            g_failures++;                                                        \
        }                                                                        \
    } while (0)

void InitIsolatedDataDir() {
    const std::filesystem::path isolated =
        std::filesystem::temp_directory_path() /
        (L"rc-streamer-test-data-" + std::to_wstring(GetCurrentProcessId()));
    std::error_code ec;
    std::filesystem::remove_all(isolated, ec);
    std::filesystem::create_directories(isolated, ec);
    SetEnvironmentVariableW(L"RINCAST_DATA_DIR", isolated.wstring().c_str());
    const std::filesystem::path resolved = rcs::DataDir();
    CHECK(resolved == isolated);
}

// Scoped environment override: restores the previous value (or removes the variable when it
// was unset) on destruction, so pinning a default-on env knob for one test never leaks into
// the ones after it.
class ScopedEnv {
   public:
    ScopedEnv(const char* name, const char* value) : m_name(name) {
        const char* prev = std::getenv(name);
        if (prev) m_previous = prev;
        _putenv_s(name, value);
    }
    ~ScopedEnv() { _putenv_s(m_name.c_str(), m_previous.c_str()); }
    ScopedEnv(const ScopedEnv&) = delete;
    ScopedEnv& operator=(const ScopedEnv&) = delete;

   private:
    std::string m_name;
    std::string m_previous;
};

void TestPcSettingsAndPersistence() {
    rcs::SettingsStore& store = rcs::SettingsStore::Get();
    // Write a crafted legacy + out-of-range settings file into isolated DataDir().
    const std::filesystem::path file = rcs::DataDir() / L"settings.json";
    {
        std::ofstream f(file);
        f << R"({
            "serverId": "test-server-id",
            "pcName": "IsolatedTestPC",
            "streamProfile": 2,
            "autoTune": false,
            "vrBitrateMbps": 9999,
            "desktopBitrateMbps": 1,
            "fecPercent": 99,
            "encodeScalePct": 25,
            "codec": "bogus",
            "openxrRuntime": "invalid",
            "audioDevices": "bogus",
            "trustedDevices": [{"id":"dev1","name":"Quest 3","publicKey":"abcd"}]
        })";
    }
    store.Load();
    const rcs::Settings s = store.Snapshot();
    CHECK(s.serverId == "test-server-id");
    CHECK(s.pcName == "IsolatedTestPC");
    CHECK(s.vrBitrateMbps == 500);       // clamped [10, 500]
    CHECK(s.desktopBitrateMbps == 5);    // clamped [5, 200]
    CHECK(s.fecPercent == 25);           // clamped [0, 25]
    CHECK(s.encodeScalePct == 50);       // positive clamped [50, 100]
    CHECK(s.codec == "auto");
    CHECK(s.openxrRuntime == "steamvr");
    CHECK(s.audioDevices == "auto");
    CHECK(s.streamProfile == 1);         // A86: ignored from disk, starts on Balanced (1)
    CHECK(s.trustedDevices.size() == 1 && s.trustedDevices[0].id == "dev1");

    // Atomic Update + ToJson invariants: streamProfile / autoTune must NOT be serialized.
    store.Update([](rcs::Settings& mut) {
        mut.vrBitrateMbps = 180;
        mut.encodeScalePct = 0;  // 0 preserves "follow profile / auto"
        mut.qualityProfileCbr = true;
    });
    const nlohmann::json serialized = store.Snapshot().ToJson(true);
    CHECK(!serialized.contains("streamProfile"));
    CHECK(!serialized.contains("autoTune"));
    CHECK(!serialized.contains("cloudRefreshTokenProtected"));
    CHECK(serialized["settingsSchema"] == rcs::kSettingsSchema);

    // Reload and confirm persistence.
    store.Load();
    CHECK(store.Snapshot().vrBitrateMbps == 180);
    CHECK(store.Snapshot().encodeScalePct == 0);
    CHECK(store.Snapshot().qualityProfileCbr == true);

    // Corrupt JSON must not crash Load().
    {
        std::ofstream f(file);
        f << "{not valid json";
    }
    store.Load();
    CHECK(store.Snapshot().vrBitrateMbps == 180);
    std::printf("streamer settings: clamping, A86 schema isolation, persistence, corrupt-guard ok\n");
}

void TestPcSettingsMalformedAndIsolated() {
    // Verify FromJson rejects non-object JSON cleanly without throwing or mutating defaults.
    const rcs::Settings defaults{};
    for (const nlohmann::json& nonObj :
         {nlohmann::json(nullptr), nlohmann::json::array({1, 2, "bad"}), nlohmann::json(123)}) {
        rcs::Settings s{};
        bool threw = false;
        try {
            s.FromJson(nonObj);
        } catch (const std::exception& e) {
            std::printf("TestPcSettingsMalformedAndIsolated: non-object FromJson threw: %s\n", e.what());
            threw = true;
        } catch (...) {
            threw = true;
        }
        CHECK(!threw);
        CHECK(s.vrBitrateMbps == defaults.vrBitrateMbps);
        CHECK(s.codec == defaults.codec);
        CHECK(s.trustedDevices.empty());
    }

    // Malformed trustedDevices must not throw or skip clamping; valid dev-ok must survive with safe defaults.
    {
        rcs::Settings s{};
        bool threw = false;
        const nlohmann::json malformed = nlohmann::json::parse(R"({
            "vrBitrateMbps": 9999,
            "trustedDevices": [
                null,
                42,
                {"id": 123},
                {"id": "dev-ok", "name": "PICO", "firstSeen": "nan", "lastSeen": 777}
            ]
        })");
        try {
            s.FromJson(malformed);
        } catch (const std::exception& e) {
            std::printf("TestPcSettingsMalformedAndIsolated: malformed trustedDevices threw: %s\n", e.what());
            threw = true;
        } catch (...) {
            threw = true;
        }
        CHECK(!threw);
        CHECK(s.vrBitrateMbps == 500);
        CHECK(s.trustedDevices.size() == 1);
        if (s.trustedDevices.size() == 1) {
            CHECK(s.trustedDevices[0].id == "dev-ok");
            CHECK(s.trustedDevices[0].name == "PICO");
            CHECK(s.trustedDevices[0].model.empty());
            CHECK(s.trustedDevices[0].firstSeen == 0);
            CHECK(s.trustedDevices[0].lastSeen == 777);
            CHECK(s.trustedDevices[0].publicKey.empty());
        }

        // Non-array trustedDevices must also be ignored safely without throwing or clearing existing devices.
        bool nonArrayThrew = false;
        try {
            s.FromJson(nlohmann::json::parse(R"({"trustedDevices": 123})"));
        } catch (...) {
            nonArrayThrew = true;
        }
        CHECK(!nonArrayThrew);
        CHECK(s.trustedDevices.size() == 1);
    }

    // SettingsStore::Load() inside isolated RINCAST_DATA_DIR with extreme scalars + malformed devices + corrupt JSON.
    const std::filesystem::path dataDir = rcs::DataDir();
    CHECK(dataDir.wstring().find(L"rc-streamer-test-data-") != std::wstring::npos);
    const std::filesystem::path file = dataDir / L"settings.json";
    rcs::SettingsStore& store = rcs::SettingsStore::Get();
    {
        std::ofstream f(file);
        f << R"({
            "vrBitrateMbps": -9999,
            "desktopBitrateMbps": 999999,
            "fecPercent": -10,
            "encodeScalePct": 999,
            "codec": 12345,
            "openxrRuntime": null,
            "audioDevices": [],
            "trustedDevices": [
                null,
                42,
                {"id": 123},
                {"id": "dev-ok", "name": "PICO", "firstSeen": "nan", "lastSeen": 777}
            ]
        })";
    }
    store.Load();
    const rcs::Settings loaded = store.Snapshot();
    CHECK(!loaded.serverId.empty());
    CHECK(!loaded.pcName.empty());
    CHECK(loaded.vrBitrateMbps == 10);
    CHECK(loaded.desktopBitrateMbps == 200);
    CHECK(loaded.fecPercent == 0);
    CHECK(loaded.encodeScalePct == 100);
    CHECK(loaded.codec == "auto");
    CHECK(loaded.openxrRuntime == "steamvr");
    CHECK(loaded.audioDevices == "auto");
    CHECK(loaded.trustedDevices.size() == 1);
    if (loaded.trustedDevices.size() == 1) {
        CHECK(loaded.trustedDevices[0].id == "dev-ok");
        CHECK(loaded.trustedDevices[0].firstSeen == 0);
        CHECK(loaded.trustedDevices[0].lastSeen == 777);
    }

    // Non-object & corrupt JSON written to isolated settings.json must not crash or corrupt valid state.
    for (const char* raw : {"null", "[]", "123", "{corrupt"}) {
        {
            std::ofstream f(file);
            f << raw;
        }
        store.Load();
        CHECK(store.Snapshot().vrBitrateMbps == 10);
        CHECK(store.Snapshot().trustedDevices.size() == 1);
    }
    std::printf("streamer settings: malformed trustedDevices, non-object JSON, extreme Load() ok\n");
}

void TestHmdLogTextHelpers() {
    using rc::HmdLogBoundary;
    using rc::HmdLogText;
    // Pure ASCII passes through; empty in, empty out.
    CHECK(HmdLogText("plain text 123", 14) == "plain text 123");
    CHECK(HmdLogText("", 0).empty());
    // Newlines/tabs survive; other C0 controls and DEL become '?'.
    CHECK(HmdLogText("a\nb\tc\rd", 7) == "a\nb\tc\rd");
    CHECK(HmdLogText("a\1b", 3) == "a?b");
    CHECK(HmdLogText("a\x7f" "b", 3) == "a?b");
    // Valid multibyte UTF-8 survives: 2-byte (©), 3-byte (中), 4-byte (U+1F600).
    CHECK(HmdLogText("\xC2\xA9", 2) == "\xC2\xA9");
    CHECK(HmdLogText("\xE4\xB8\xAD", 3) == "\xE4\xB8\xAD");
    CHECK(HmdLogText("\xF0\x9F\x98\x80", 4) == "\xF0\x9F\x98\x80");
    // Overlong encodings, UTF-16 surrogates and out-of-range code points reject byte-per-byte.
    CHECK(HmdLogText("\xC0\xAF", 2) == "??");
    CHECK(HmdLogText("\xE0\x80\xAF", 3) == "???");
    CHECK(HmdLogText("\xED\xA0\x80", 3) == "???");
    CHECK(HmdLogText("\xF4\x90\x80\x80", 4) == "????");
    CHECK(HmdLogText("\xF4\x8F\xBF\xBF", 4) == "\xF4\x8F\xBF\xBF");  // U+10FFFF stays
    // A truncated lead becomes '?' and does not eat the following byte.
    CHECK(HmdLogText("\xE4\xB8", 2) == "??");
    CHECK(HmdLogText("a\xE4\xB8" "b", 4) == "a??b");
    // Boundary: a character cut by the chunk end shortens the prefix to the last complete
    // character; the full buffer keeps everything.
    {
        const char buf[] = "ab\xE4\xB8\xAD";
        CHECK(HmdLogBoundary(buf, 2) == 2);
        CHECK(HmdLogBoundary(buf, 3) == 2);  // the lead byte at [2] needs 2 more bytes
        CHECK(HmdLogBoundary(buf, 4) == 2);
        CHECK(HmdLogBoundary(buf, 5) == 5);
    }
    // Run-id sanitizing: traversal and odd characters become '_', oversize/empty rejected.
    {
        std::string run = "../../evil";
        CHECK(rc::SanitizeHmdLogRunId(run) && run == std::string(6, '_') + "evil");  // no traversal left
        run = "20261128-172630";
        CHECK(rc::SanitizeHmdLogRunId(run) && run == "20261128-172630");
        run.assign(64, 'a');
        CHECK(rc::SanitizeHmdLogRunId(run));
        run.assign(65, 'a');
        CHECK(!rc::SanitizeHmdLogRunId(run));
        run.clear();
        CHECK(!rc::SanitizeHmdLogRunId(run));
    }
    std::printf("hmd log text: ASCII/UTF-8 cleaning, boundary, run-id sanitize ok\n");
}

// The PC's three log-detail tiers (Settings::logLevel) and the filter the headset-log
// relay runs through. Pure functions in util_log_filter.h - no log file, no session and
// no settings store, which is the reason the tier logic lives in a header instead of
// inside FileLogSink where nothing offline can reach it.
void TestLogVerbosityFilter() {
    using namespace rcs::logfilter;
    // The tiers and their thresholds. An out-of-range value clamps instead of falling
    // through to a threshold nobody chose.
    CHECK(ClampDetail(-1) == kDetailMinimal && ClampDetail(1) == kDetailStandard &&
          ClampDetail(7) == kDetailFull);
    CHECK(Threshold(-5) == rc::LogLevel::Warn);
    CHECK(Threshold(kDetailMinimal) == rc::LogLevel::Warn);
    CHECK(Threshold(kDetailStandard) == rc::LogLevel::Info);
    CHECK(Threshold(kDetailFull) == rc::LogLevel::Debug);
    CHECK(Threshold(9) == rc::LogLevel::Debug);

    // ---- the PC's own lines ---------------------------------------------------
    // Minimal keeps warnings and errors and drops the per-second telemetry...
    CHECK(KeepsOwnLine(kDetailMinimal, rc::LogLevel::Error, "VR bridge failed to start"));
    CHECK(KeepsOwnLine(kDetailMinimal, rc::LogLevel::Warn, "Failed to roll back a setting"));
    CHECK(!KeepsOwnLine(kDetailMinimal, rc::LogLevel::Info, "rc diag 1s: game 90/s enc 90/s"));
    CHECK(!KeepsOwnLine(kDetailMinimal, rc::LogLevel::Debug, "Stream 0 throughput: 12.3 Mbps"));
    // ...but the skeleton of a session survives it, matched by prefix.
    for (const char* milestone : {"RinCast Streamer 2.3.0 (abc1234) starting on Windows 11",
                                  "RinCast Streamer stopped",
                                  "Stream server listening on UDP 9119",
                                  "VR bridge ready on RinCastVRBridge.v1",
                                  "GPU: NVIDIA GeForce RTX 4090 (vendor=0x10DE, luid=0)",
                                  "Headset PICO 4 (PICOA8110) connected from 192.168.1.20",
                                  "Headset initial settings: codec=hevc tenBit=0",
                                  "Session with PICO 4 closed (disconnected_by_pc)",
                                  "Input route for this headset: desktop input allowed",
                                  "Capturing DISPLAY1 (2560x1440)",
                                  "Desktop monitor 0 (DISPLAY1): 2560x1440 rot=0",
                                  "Desktop: stopped 1 monitor stream(s)",
                                  "Streaming audio from RinCast Speaker (pinned=1)",
                                  "Audio: restored the Windows default devices",
                                  "VR stream: device tune pico4 (balanced): maxFrameKb 900",
                                  "VR encoder active: backend=nvenc codec=hevc",
                                  "VR state: idle -> running (raw=running, producer=steamvr)",
                                  "VR: first frame from SteamVR (2416x2416, format 10)",
                                  "VR: frames are reaching the headset",
                                  "NVENC P4 2416x2416 @90 fps, ceiling 100000 kbps",
                                  "AMF h264 1920x1080 @60 fps, 40000 kbps",
                                  "MediaFoundation hevc 1920x1080 @60 fps, 40000 kbps",
                                  "SteamVR: starting with RinCast's driver forced",
                                  "Launching Half-Life: Alyx",
                                  "PC setting changed: logLevel = 1 -> 0",
                                  "Settings batch: rebuilt vr=1 desktop=1"})
        CHECK(KeepsOwnLine(kDetailMinimal, rc::LogLevel::Info, milestone));
    // A prefix has to anchor at the start of the line, and the whitelist only ever
    // rescues Info: a Debug line that happens to begin with one is still Debug.
    CHECK(!KeepsOwnLine(kDetailMinimal, rc::LogLevel::Info, "slow-frames seq=1 RinCast Streamer"));
    CHECK(!KeepsOwnLine(kDetailMinimal, rc::LogLevel::Debug, "RinCast Streamer starting"));
    // Standard needs no whitelist - everything from Info up passes - and Full keeps the
    // Debug telemetry the other two tiers drop.
    CHECK(KeepsOwnLine(kDetailStandard, rc::LogLevel::Info, "rc diag 1s: game 90/s enc 90/s"));
    CHECK(!KeepsOwnLine(kDetailStandard, rc::LogLevel::Debug, "rc diag 1s lost: drops 0"));
    CHECK(KeepsOwnLine(kDetailFull, rc::LogLevel::Debug, "rc diag 1s lost: drops 0"));
    CHECK(KeepsOwnLine(kDetailFull, rc::LogLevel::Debug, "anything at all"));

    // ---- the relayed headset log (rc::msg::kHmdLog) ---------------------------
    const std::string d = "[2026-12-28 01:02:03.456] [D] rc vr rx 1s: 12.3 Mbps in\n";
    const std::string i = "[2026-12-28 01:02:03.457] [I] VR state sync: idle -> running\n";
    const std::string w = "[2026-12-28 01:02:03.458] [W] Tier 2 failed, falling back\n";
    const std::string e = "[2026-12-28 01:02:03.459] [E] decoder rejected the frame\n";
    const std::string banner = "=== RinCast headset log started 2026-12-28 01:02:03.400 ===\n";
    const std::string cut = "[... truncated earlier 4096 bytes of previous headset log ...]\n";
    CHECK(HmdLineTag(d) == 'D' && HmdLineTag(i) == 'I' && HmdLineTag(w) == 'W' && HmdLineTag(e) == 'E');
    // No stamp, no tag: the run banners and an unstamped line are kept by every tier.
    CHECK(HmdLineTag(banner) == 0 && HmdLineTag(cut) == 0 && HmdLineTag("a bare trace line\n") == 0);
    CHECK(IsHmdRunEvidence(banner) && IsHmdRunEvidence(cut) && !IsHmdRunEvidence(d));
    // A message that itself contains "] [D] " is not a Debug line: the tag is the SECOND
    // bracketed token of the line, never a later one.
    CHECK(HmdLineTag("[2026-12-28 01:02:03.460] [I] quoted \"] [D] \" inside\n") == 'I');

    std::string carry;
    // Full keeps every byte and never holds a tail back.
    CHECK(FilterHmdLogChunk(d + i + w + e, kDetailFull, carry, false) == d + i + w + e);
    CHECK(carry.empty());
    carry.clear();
    CHECK(FilterHmdLogChunk(d + i + w + e, kDetailStandard, carry, false) == i + w + e);
    CHECK(carry.empty());
    carry.clear();
    CHECK(FilterHmdLogChunk(d + i + w + e, kDetailMinimal, carry, false) == w + e);
    CHECK(carry.empty());
    // The run banners and an unstamped line survive even Minimal: they say whether the
    // run is whole, which is the point of relaying the headset's log at all.
    carry.clear();
    CHECK(FilterHmdLogChunk(banner + d + cut + i + w, kDetailMinimal, carry, false) == banner + cut + w);
    CHECK(carry.empty());
    carry.clear();
    CHECK(FilterHmdLogChunk("a stack trace line with no stamp\n" + d, kDetailMinimal, carry, false) ==
          "a stack trace line with no stamp\n");

    // The headset cuts its chunks on a UTF-8 CHARACTER boundary (rc::HmdLogBoundary),
    // not on a newline, so a line routinely arrives in two pieces. Judging the second
    // piece on its own would read it as unstamped and keep it - this split is exactly
    // that case, cut between the '[' and the 'I' of the level tag.
    const std::string tailPiece = "I] VR state sync: idle -> running\n";
    CHECK(HmdLineTag(tailPiece) == 0);
    CHECK(HmdLineKept(tailPiece, kDetailMinimal));  // what a filter without a carry would write
    carry.clear();
    const std::string both = d + i;
    const size_t split = d.size() + 27;  // inside i, between its '[' and its 'I'
    CHECK(i.substr(27) == tailPiece);
    // First piece: the Debug line is judged and dropped, the unfinished Info line is held.
    CHECK(FilterHmdLogChunk(both.substr(0, split), kDetailMinimal, carry, false).empty());
    CHECK(carry == i.substr(0, 27));
    // Second piece: joined back up it IS an Info line, so Minimal drops it too.
    CHECK(FilterHmdLogChunk(both.substr(split), kDetailMinimal, carry, false).empty());
    CHECK(carry.empty());
    // A Warn split the same way still reaches the file, whole and in order.
    carry.clear();
    CHECK(FilterHmdLogChunk(w.substr(0, 12), kDetailMinimal, carry, false).empty());
    CHECK(carry == "[2026-12-28 ");
    CHECK(FilterHmdLogChunk(w.substr(12), kDetailMinimal, carry, false) == w);
    CHECK(carry.empty());
    // A chunk with no newline at all is held whole up to kMaxHmdCarryBytes; past that
    // bound the head is classified once and an in-band sentinel tracks keep/drop until '\n'.
    carry.clear();
    const std::string huge(kMaxHmdCarryBytes + 1, 'x');
    CHECK(FilterHmdLogChunk(huge, kDetailMinimal, carry, false) == std::string(kMaxHmdCarryBytes, 'x'));
    CHECK(carry == kCarryKeepLine);
    CHECK(FilterHmdLogChunk("y\n", kDetailMinimal, carry, false) == "y\n");
    CHECK(carry.empty());
    // `last` (the message's "final") judges the tail instead of holding it, so a run
    // that ends mid-line still writes what arrived.
    carry.clear();
    CHECK(FilterHmdLogChunk(w.substr(0, 20), kDetailMinimal, carry, false).empty());
    CHECK(!carry.empty());
    CHECK(FilterHmdLogChunk(w.substr(20), kDetailMinimal, carry, true) == w);
    CHECK(carry.empty());
    // Valid split Warn/Error line with NO trailing newline and last == true must be KEPT.
    carry.clear();
    const std::string wNoNl = "[2026-12-28 01:02:03.456] [W] trailing warning without newline";
    CHECK(FilterHmdLogChunk(wNoNl.substr(0, 20), kDetailMinimal, carry, false).empty());
    CHECK(FilterHmdLogChunk(wNoNl.substr(20), kDetailMinimal, carry, true) == wNoNl);
    CHECK(carry.empty());
    carry.clear();
    const std::string eNoNl = "[2026-12-28 01:02:03.456] [E] trailing error without newline";
    CHECK(FilterHmdLogChunk(eNoNl.substr(0, 15), kDetailMinimal, carry, false).empty());
    CHECK(FilterHmdLogChunk(eNoNl.substr(15), kDetailMinimal, carry, true) == eNoNl);
    CHECK(carry.empty());
    // Debug overflow at Minimal emits "" across both chunks and clears carry at '\n'.
    carry.clear();
    const std::string dbgPrefix = "[2026-12-28 01:02:03.456] [D] ";
    const std::string dbgTail(kMaxHmdCarryBytes, 'z');
    CHECK(FilterHmdLogChunk(dbgPrefix + dbgTail, kDetailMinimal, carry, false).empty());
    CHECK(carry == kCarryDropLine);
    CHECK(FilterHmdLogChunk("tail\n", kDetailMinimal, carry, false).empty());
    CHECK(carry.empty());
    // Warn overflow keeps a UTF-8-safe truncated prefix (straddling 2-byte 'é' is backed up).
    carry.clear();
    const std::string warnPrefix = "[2026-12-28 01:02:03.456] [W] ";
    const std::string warnPad(kMaxHmdCarryBytes - warnPrefix.size() - 1, 'w');
    const std::string warnHuge = warnPrefix + warnPad + "\xc3\xa9" + "more";
    const std::string warnOut = FilterHmdLogChunk(warnHuge, kDetailMinimal, carry, false);
    CHECK(warnOut == warnPrefix + warnPad);
    CHECK(warnOut.size() == kMaxHmdCarryBytes - 1);
    CHECK(carry == kCarryKeepLine);
    CHECK(FilterHmdLogChunk("tail\n", kDetailMinimal, carry, false) == "tail\n");
    CHECK(carry.empty());
    // Trailing remainder past kMaxHmdCarryBytes after a newline must also enforce the bound.
    carry.clear();
    const std::string nlOverflow = "\n" + std::string(100000, 'z');
    const std::string nlOut = FilterHmdLogChunk(nlOverflow, kDetailMinimal, carry, false);
    CHECK(nlOut == "\n" + std::string(kMaxHmdCarryBytes, 'z'));
    CHECK(carry.size() <= kMaxHmdCarryBytes);
    CHECK(carry == kCarryKeepLine);
    CHECK(FilterHmdLogChunk("end\n", kDetailMinimal, carry, false) == "end\n");
    CHECK(carry.empty());
    // Keep-mode sentinel carried into a >64 KB continuation chunk with no newline: the emitted
    // prefix stays within the per-line carry bound, UTF-8-safe, and the sentinel persists until '\n'.
    carry.clear();
    CHECK(FilterHmdLogChunk(warnHuge, kDetailMinimal, carry, false).size() <= kMaxHmdCarryBytes);
    CHECK(carry == kCarryKeepLine);
    const std::string contHead(kMaxHmdCarryBytes - 1, 'q');
    const std::string contChunk = contHead + "\xc3\xa9" + "tail";  // 2-byte 'é' straddles the bound
    const std::string contOut = FilterHmdLogChunk(contChunk, kDetailMinimal, carry, false);
    CHECK(contOut.size() == kMaxHmdCarryBytes - 1);  // backed off before the lead byte of 'é'
    CHECK(contOut == contHead);
    CHECK(carry == kCarryKeepLine);
    CHECK(FilterHmdLogChunk("end\n", kDetailMinimal, carry, false) == "end\n");
    CHECK(carry.empty());
    std::printf("log detail: tier thresholds, milestone whitelist, hmd relay filter + carry ok\n");
}

void TestPcSettingsLogPrivacyAndDiff() {
    rcs::Settings s;
    s.serverId = "srv";
    s.pcName = "PC";
    s.cloudUserName = "ana";
    s.cloudEmail = "ana@example.com";
    s.cloudUrl = "https://example.com";
    s.cloudRefreshTokenProtected = "refresh-secret";
    auto& device = s.trustedDevices.emplace_back();
    device.id = "dev1";
    device.name = "Quest 3";
    device.publicKey = "pubkey";
    s.audioDevices = "rincast";
    const nlohmann::json view = rcs::PcSettingsForLog(s);
    CHECK(!view.contains("trustedDevices"));
    CHECK(!view.contains("serverId"));
    CHECK(!view.contains("pcName"));
    CHECK(!view.contains("cloudUserName"));
    CHECK(!view.contains("cloudEmail"));
    CHECK(!view.contains("cloudUrl"));
    CHECK(!view.contains("settingsSchema"));
    CHECK(!view.contains("cloudRefreshTokenProtected"));
    CHECK(view.contains("audioDevices") && view["audioDevices"] == "rincast");
    CHECK(view.contains("codec") && view.contains("adaptiveBitrate"));

    // Diff detection across bool / int / float / string; unchanged keys are not listed.
    const nlohmann::json before = view;
    nlohmann::json after = view;
    after["codec"] = "hevc";
    after["tenBit"] = !after["tenBit"].get<bool>();
    after["vrBitrateMbps"] = after["vrBitrateMbps"].get<int>() + 50;
    after["foveaSize"] = 0.45;
    const nlohmann::json changes = rcs::SettingChanges(before, after);
    CHECK(changes.size() == 4);
    bool sawCodec = false, sawTenBit = false, sawVr = false, sawFovea = false;
    for (const auto& change : changes) {
        const std::string key = change["key"];
        sawCodec |= key == "codec";
        sawTenBit |= key == "tenBit";
        sawVr |= key == "vrBitrateMbps";
        sawFovea |= key == "foveaSize";
    }
    CHECK(sawCodec && sawTenBit && sawVr && sawFovea);
    CHECK(rcs::SettingChanges(before, before).empty());

    // Silent load (emitLog=false) must not emit "PC settings loaded", allowing App::Init to gate log rotation on recordLogs.
    {
        rcs::SettingsStore::Get().Update([](rcs::Settings& cfg) { cfg.recordLogs = true; });
        static std::vector<std::string> captured;
        captured.clear();
        rc::SetLogSink([](rc::LogLevel, const char* msg) { captured.emplace_back(msg ? msg : ""); });
        rcs::SettingsStore::Get().Load(false);
        const bool silentClean = captured.empty();
        rcs::SettingsStore::Get().Load(true);
        bool sawLoaded = false;
        for (const auto& line : captured) sawLoaded |= line.find("PC settings loaded:") != std::string::npos;
        rc::SetLogSink(nullptr);
        CHECK(silentClean);
        CHECK(sawLoaded);
    }
    std::printf("pc settings log: privacy omissions, audioDevices kept, field diff, silent load ok\n");
}

void TestVrBridgeHostAndClient() {
    const std::wstring pid = std::to_wstring(GetCurrentProcessId());
    const std::wstring shmName = L"Local\\RinCastVRBridge.Test." + pid;
    const std::wstring frameEvtName = L"Local\\RinCastVRFrameReady.Test." + pid;
    const std::wstring trackEvtName = L"Local\\RinCastVRTracking.Test." + pid;
    const rcvr::BridgeNames names{shmName.c_str(), frameEvtName.c_str(), trackEvtName.c_str()};

    rcs::VrBridgeHost host;
    CHECK(host.Start(names));
    CHECK(host.Device() != nullptr);

    rcvr::BridgeClient client;
    CHECK(client.Open(names));
    CHECK(client.StreamerAlive());

    rcvr::DisplayConfig cfg{};
    cfg.eyeWidth = 1024;
    cfg.eyeHeight = 1024;
    cfg.refreshRate = 90.f;
    cfg.ipd = 0.063f;
    cfg.fovTan[0][0] = cfg.fovTan[0][1] = cfg.fovTan[0][2] = cfg.fovTan[0][3] = 1.0f;
    cfg.fovTan[1][0] = cfg.fovTan[1][1] = cfg.fovTan[1][2] = cfg.fovTan[1][3] = 1.0f;
    CHECK(!host.Configure(cfg));
    CHECK(host.TextureGeneration() == 1);
    CHECK(host.SlotTexture(0) != nullptr && host.SlotTexture(2) != nullptr);

    // Bump resolution -> textures regenerate & configGeneration increments.
    const LONG genBefore = client.shared()->configGeneration;
    cfg.eyeWidth = 1280;
    cfg.eyeHeight = 1280;
    host.Configure(cfg);
    CHECK(host.TextureGeneration() == 2);
    CHECK(client.shared()->configGeneration > genBefore);

    // Toggle 10-bit without changing resolution/refresh/FOV -> textures regenerate & configGeneration increments.
    const LONG genBefore10 = client.shared()->configGeneration;
    host.Configure(cfg, true);
    CHECK(host.TextureGeneration() == 3);
    CHECK(client.shared()->textureFormat == DXGI_FORMAT_R10G10B10A2_TYPELESS);
    CHECK(client.shared()->configGeneration > genBefore10);

    // Concurrent seqlock stress: writer bumps monotonically coherent sequence/position while reader checks zero tears.
    std::atomic<bool> stopSeqlock{false};
    std::atomic<uint64_t> reads{0};
    std::thread reader([&] {
        rcvr::TrackingSnapshot snap{};
        while (!stopSeqlock) {
            if (rcvr::ReadTracking(client.shared(), snap)) {
                CHECK(std::fabs(snap.hmd.position[0] - float(snap.sequence)) < 0.01f);
                CHECK(snap.headsetTargetNs == snap.sequence * 1000ULL);
                reads++;
            }
        }
    });
    for (uint64_t seq = 1; seq <= 25000; seq++) {
        rcvr::TrackingSnapshot s{};
        s.sequence = seq;
        s.receivedPcNs = rcvr::QpcNowNs();
        s.targetDisplayPcNs = s.receivedPcNs + 40'000'000;
        s.headsetTargetNs = seq * 1000ULL;
        s.flags = 1;
        s.hmd.position[0] = float(seq);
        host.PublishTracking(s, (seq % 5) != 0);
    }
    stopSeqlock = true;
    reader.join();
    CHECK(reads.load() >= 100);

    // LookupTracking cache hit & clockValid echo.
    int64_t targetNs = 0;
    bool clockValid = false;
    CHECK(host.LookupTracking(24999, targetNs, clockValid));
    CHECK(clockValid == true);
    CHECK(host.LookupTracking(25000, targetNs, clockValid));
    CHECK(clockValid == false);

    // Test concurrent SlipVsync vs HeartbeatLoop (regression guard against lost RMW updates!).
    const int64_t epochBefore = client.shared()->vsyncEpochNs;
    std::thread slipA([&] {
        for (int i = 0; i < 40; i++) {
            host.SlipVsync(100'000);  // 40 * 0.1 ms = 4 ms
            rc::SleepMs(1);
        }
    });
    std::thread slipB([&] {
        for (int i = 0; i < 40; i++) {
            host.SlipVsync(100'000);  // + 4 ms -> total 8 ms (< 50 ms cap)
            rc::SleepMs(1);
        }
    });
    slipA.join();
    slipB.join();
    // Wait long enough for HeartbeatLoop to drain 8 ms at kVrPhaseSlipRate (0.03 -> ~267 ms).
    rc::SleepMs(480);
    const int64_t epochAfter = client.shared()->vsyncEpochNs;
    const double slippedMs = double(epochAfter - epochBefore) / 1e6;
    CHECK(slippedMs >= 7.2 && slippedMs <= 8.8);

    // Haptics ring > kHapticsRing (32) wrap test.
    std::atomic<uint32_t> hapticsSeen{0};
    std::atomic<uint32_t> lastSeq{0};
    host.SetHapticHandler([&](const rcvr::HapticEvent& e) {
        CHECK(e.sequence > lastSeq.load());
        lastSeq = e.sequence;
        hapticsSeen++;
    });
    for (int i = 0; i < 48; i++) {
        client.PushHaptic(uint32_t(i & 1), 0.02f, 160.f, 0.5f);
        rc::SleepMs(2);
    }
    rc::SleepMs(40);
    CHECK(hapticsSeen.load() >= 45);

    // Slot acquire / publish / release lifecycle.
    const int slot = client.AcquireSlot();
    CHECK(slot >= 0);
    client.shared()->slots[slot].frameIndex = 77;
    client.PublishSlot(slot);
    CHECK(client.Untaken(slot, 77));
    InterlockedExchange(&client.shared()->slots[slot].state, rcvr::kSlotFree);
    CHECK(!client.Untaken(slot, 77));

    // UTF-8 safe truncation check for VrBridgeHost::ApplicationName().
    {
        const size_t cap = sizeof(client.shared()->applicationName);
        std::string longApp(cap - 3, 'A');
        longApp += "\xE6\xB5\x8B\xE8\xAF\x95";  // "测试" straddles fixed buffer boundary
        std::memset(client.shared()->applicationName, 0, cap);
        std::memcpy(client.shared()->applicationName, longApp.data(), std::min(longApp.size(), cap - 1));
        const std::string appName = host.ApplicationName();
        CHECK(appName.size() == cap - 3);
        const std::string serialized = nlohmann::json({{"app", appName}}).dump();
        CHECK(!serialized.empty());
    }

    client.Close();
    host.Stop();
    std::printf("streamer VrBridgeHost + BridgeClient: seqlock, lookup, slip CAS (%.1f ms), haptics wrap ok\n",
                slippedMs);
}

void TestVrBridgeHostHapticsRaceAndBurst() {
    const std::wstring pid = std::to_wstring(GetCurrentProcessId());
    const std::wstring shmName = L"Local\\RinCastVRBridge.HapticsTest." + pid;
    const std::wstring frameEvtName = L"Local\\RinCastVRFrameReady.HapticsTest." + pid;
    const std::wstring trackEvtName = L"Local\\RinCastVRTracking.HapticsTest." + pid;
    const rcvr::BridgeNames names{shmName.c_str(), frameEvtName.c_str(), trackEvtName.c_str()};

    rcs::VrBridgeHost host;
    CHECK(host.Start(names));
    rcvr::Shared* shared = host.Shared();
    CHECK(shared != nullptr);

    rcvr::BridgeClient client;
    CHECK(client.Open(names));

    std::mutex rxMutex;
    std::vector<rcvr::HapticEvent> rx;
    host.SetHapticHandler([&](const rcvr::HapticEvent& e) {
        std::lock_guard lock(rxMutex);
        rx.push_back(e);
    });

    auto waitForSeq = [&](uint32_t targetSeq, int timeoutMs, rcvr::HapticEvent& out) {
        const int64_t deadline = rcvr::QpcNowNs() + int64_t(timeoutMs) * 1'000'000LL;
        while (rcvr::QpcNowNs() < deadline) {
            {
                std::lock_guard lock(rxMutex);
                for (const auto& ev : rx) {
                    if (ev.sequence == targetSeq) {
                        out = ev;
                        return true;
                    }
                }
            }
            rc::SleepMs(2);
        }
        return false;
    };

    // 1. Split-write race: reserve slot, sleep 4 ms (and ensure HeartbeatLoop polls at least once)
    //    BEFORE writing fields + MemoryBarrier() + e.sequence = index + 1.
    {
        // Enable small vsync drift so HeartbeatLoop updates vsyncEpochNs every poll cycle.
        host.ShiftVsync(5'000'000);
        rc::SleepMs(2);

        const LONG idx = InterlockedIncrement(&shared->hapticsWrite) - 1;
        const int64_t tStart = rcvr::QpcNowNs();
        int64_t prevEpoch = shared->vsyncEpochNs;
        int epochChanges = 0;
        const int64_t pollDeadline = tStart + 250'000'000LL;
        while ((epochChanges < 2 || (rcvr::QpcNowNs() - tStart) < 4'000'000LL) &&
               rcvr::QpcNowNs() < pollDeadline) {
            rc::SleepMs(1);
            const int64_t curEpoch = shared->vsyncEpochNs;
            if (curEpoch != prevEpoch) {
                prevEpoch = curEpoch;
                epochChanges++;
            }
        }
        CHECK(epochChanges >= 2);

        rcvr::HapticEvent& e = shared->haptics[uint32_t(idx) % uint32_t(rcvr::kHapticsRing)];
        e.hand = 1;
        e.durationS = 0.125f;
        e.frequency = 240.0f;
        e.amplitude = 0.875f;
        MemoryBarrier();
        e.sequence = uint32_t(idx + 1);

        rcvr::HapticEvent got{};
        // 800 ms instead of 200 ms: this ring-poll deadline was historically missed under parallel
        // gate load (the bridge pump thread just gets descheduled). Timeout widened upward ONLY -
        // the delivery check itself, its exact sequence/field assertions, stay untouched.
        const bool delivered = waitForSeq(uint32_t(idx + 1), 800, got);
        CHECK(delivered);
        if (delivered) {
            CHECK(got.sequence == uint32_t(idx + 1));
            CHECK(got.hand == 1u);
            CHECK(std::fabs(got.durationS - 0.125f) < 1e-5f);
            CHECK(std::fabs(got.frequency - 240.0f) < 1e-3f);
            CHECK(std::fabs(got.amplitude - 0.875f) < 1e-5f);
        }
    }

    // 2a. Abandoned/dead producer slot (> 65 ms without publishing e.sequence) must not stall subsequent events.
    {
        const LONG abandonedIdx = InterlockedIncrement(&shared->hapticsWrite) - 1;
        rc::SleepMs(75);
        client.PushHaptic(0, 0.05f, 180.0f, 0.65f);

        rcvr::HapticEvent gotValid{};
        const bool validDelivered = waitForSeq(uint32_t(abandonedIdx + 2), 250, gotValid);
        CHECK(validDelivered);
        if (validDelivered) {
            CHECK(gotValid.hand == 0u);
            CHECK(std::fabs(gotValid.durationS - 0.05f) < 1e-5f);
            CHECK(std::fabs(gotValid.frequency - 180.0f) < 1e-3f);
            CHECK(std::fabs(gotValid.amplitude - 0.65f) < 1e-5f);
        }
        bool abandonedDelivered = false;
        {
            std::lock_guard lock(rxMutex);
            for (const auto& ev : rx) {
                if (ev.sequence == uint32_t(abandonedIdx + 1)) abandonedDelivered = true;
            }
        }
        CHECK(!abandonedDelivered);
    }

    // 2b. Abandoned slot followed immediately by a valid event must unblock once wait timeout expires.
    {
        const LONG abandonedIdx2 = InterlockedIncrement(&shared->hapticsWrite) - 1;
        client.PushHaptic(1, 0.075f, 220.0f, 0.45f);

        rcvr::HapticEvent gotValid2{};
        const bool validDelivered2 = waitForSeq(uint32_t(abandonedIdx2 + 2), 350, gotValid2);
        CHECK(validDelivered2);
        if (validDelivered2) {
            CHECK(gotValid2.hand == 1u);
            CHECK(std::fabs(gotValid2.durationS - 0.075f) < 1e-5f);
            CHECK(std::fabs(gotValid2.frequency - 220.0f) < 1e-3f);
            CHECK(std::fabs(gotValid2.amplitude - 0.45f) < 1e-5f);
        }
        bool abandonedDelivered2 = false;
        {
            std::lock_guard lock(rxMutex);
            for (const auto& ev : rx) {
                if (ev.sequence == uint32_t(abandonedIdx2 + 1)) abandonedDelivered2 = true;
            }
        }
        CHECK(!abandonedDelivered2);
    }

    // 3. High-concurrency wrap/burst preserves valid monotonic sequence & untorn payload.
    {
        std::atomic<uint32_t> prevBurstSeq{0};
        std::atomic<uint32_t> burstCount{0};
        std::atomic<uint32_t> tornErrors{0};
        const uint32_t baseSeq = uint32_t(shared->hapticsWrite);
        host.SetHapticHandler([&](const rcvr::HapticEvent& e) {
            const uint32_t prev = prevBurstSeq.exchange(e.sequence);
            if (e.sequence == 0 || e.sequence <= baseSeq || e.sequence <= prev) {
                tornErrors++;
            }
            if (e.hand == 0) {
                if (std::fabs(e.durationS - 0.01f) > 1e-5f || std::fabs(e.frequency - 100.0f) > 1e-3f ||
                    std::fabs(e.amplitude - 0.25f) > 1e-5f) {
                    tornErrors++;
                }
            } else if (e.hand == 1) {
                if (std::fabs(e.durationS - 0.03f) > 1e-5f || std::fabs(e.frequency - 300.0f) > 1e-3f ||
                    std::fabs(e.amplitude - 0.75f) > 1e-5f) {
                    tornErrors++;
                }
            } else {
                tornErrors++;
            }
            burstCount++;
        });

        std::vector<std::thread> producers;
        for (int t = 0; t < 4; t++) {
            producers.emplace_back([&, t] {
                for (int i = 0; i < 120; i++) {
                    if (((t + i) & 1) == 0) {
                        client.PushHaptic(0, 0.01f, 100.0f, 0.25f);
                    } else {
                        client.PushHaptic(1, 0.03f, 300.0f, 0.75f);
                    }
                }
            });
        }
        for (auto& p : producers) p.join();
        rc::SleepMs(10);
        client.PushHaptic(1, 0.03f, 300.0f, 0.75f);
        const uint32_t expectedFinalSeq = uint32_t(shared->hapticsWrite);
        const int64_t burstDeadline = rcvr::QpcNowNs() + 300'000'000LL;
        while (prevBurstSeq.load() < expectedFinalSeq && rcvr::QpcNowNs() < burstDeadline) {
            rc::SleepMs(2);
        }
        CHECK(tornErrors.load() == 0);
        CHECK(burstCount.load() >= 1);
        CHECK(prevBurstSeq.load() == expectedFinalSeq);
    }

    // 4. Clean Start() reset after Stop() re-initializes read cursor & delivers sequence == 1.
    client.Close();
    host.Stop();
    CHECK(host.Start(names));
    CHECK(client.Open(names));
    {
        std::lock_guard lock(rxMutex);
        rx.clear();
    }
    host.SetHapticHandler([&](const rcvr::HapticEvent& e) {
        std::lock_guard lock(rxMutex);
        rx.push_back(e);
    });
    client.PushHaptic(0, 0.04f, 150.0f, 0.5f);
    rcvr::HapticEvent restarted{};
    // Same widening as step 1: post-restart delivery rides the freshly spawned pump thread, which
    // is exactly when a loaded box schedules it last. Only the deadline moved; the sequence == 1
    // assertion is unchanged.
    CHECK(waitForSeq(1u, 800, restarted));
    CHECK(restarted.sequence == 1u);

    client.Close();
    host.Stop();
    std::printf("streamer VrBridgeHost haptics race, abandoned-slot, burst & restart ok\n");
}

static ComPtr<ID3D11Device> CreateHardwareOrWarpDevice(ComPtr<ID3D11DeviceContext>& ctx) {
    auto adapter = rcs::PreferredAdapter();
    if (adapter) {
        if (auto dev = rcs::CreateDevice(adapter.Get(), &ctx)) return dev;
    }
    const D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    ComPtr<ID3D11Device> dev;
    if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT, &fl, 1,
                                    D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        return dev;
    }
    return nullptr;
}

void TestRealGpuFoveatorAndColorConverter() {
    ComPtr<ID3D11DeviceContext> ctx;
    auto dev = CreateHardwareOrWarpDevice(ctx);
    CHECK(dev != nullptr);
    if (!dev) return;

    constexpr uint32_t eyeW = 512, eyeH = 512, fullW = eyeW * 2;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = fullW;
    td.Height = eyeH;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;

    // Paint left half mid-gray (128,128,128) and right half bright green (0,255,0).
    std::vector<uint8_t> pixels(size_t(fullW) * eyeH * 4);
    for (uint32_t y = 0; y < eyeH; y++) {
        for (uint32_t x = 0; x < fullW; x++) {
            uint8_t* px = &pixels[(size_t(y) * fullW + x) * 4];
            if (x < eyeW) {
                px[0] = 128; px[1] = 128; px[2] = 128; px[3] = 255;
            } else {
                px[0] = 0; px[1] = 255; px[2] = 0; px[3] = 255;
            }
        }
    }
    D3D11_SUBRESOURCE_DATA init{pixels.data(), fullW * 4, 0};
    ComPtr<ID3D11Texture2D> srcTex;
    CHECK(SUCCEEDED(dev->CreateTexture2D(&td, &init, &srcTex)));

    // 1. Test Foveator::Squeeze output geometry and center color preservation.
    rcs::Foveator fov;
    const uint32_t fovEyeW = rcs::Foveator::EncodedSize(eyeW, 0.45f);
    const uint32_t fovEyeH = rcs::Foveator::EncodedSize(eyeH, 0.45f);
    CHECK(fovEyeW > 0 && fovEyeW < eyeW);
    {
        const float qnan = std::numeric_limits<float>::quiet_NaN();
        const float inf = std::numeric_limits<float>::infinity();
        CHECK(rcs::Foveator::EncodedSize(eyeW, qnan, inf) == fovEyeW);
        CHECK(rcs::Foveator::EncodedSize(eyeW, 0.45f, qnan) == fovEyeW);
        const float apNan = rcs::Foveator::AutoPeriphery(qnan, 90.0f, 45);
        CHECK(std::isfinite(apNan) && std::fabs(apNan - 0.50f) < 1e-6f);
        const float apFpsNan = rcs::Foveator::AutoPeriphery(0.45f, qnan, 45);
        CHECK(std::isfinite(apFpsNan) && std::fabs(apFpsNan - 0.50f) < 1e-6f);
        const float apTight = rcs::Foveator::AutoPeriphery(0.45f, 90.0f, 45);
        CHECK(std::isfinite(apTight) && apTight >= rc::bounds::kFoveaPeripheryMin && apTight <= 0.50f);
    }
    CHECK(fov.Init(dev.Get(), eyeW, eyeH, fovEyeW, fovEyeH, 0.45f));
    const float starts[2][2] = {{0.275f, 0.275f}, {0.275f, 0.275f}};
    CHECK(fov.Squeeze(ctx.Get(), srcTex.Get(), starts));

    D3D11_TEXTURE2D_DESC fovDesc{};
    fov.Output()->GetDesc(&fovDesc);
    fovDesc.Usage = D3D11_USAGE_STAGING;
    fovDesc.BindFlags = 0;
    fovDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> fovStaging;
    CHECK(SUCCEEDED(dev->CreateTexture2D(&fovDesc, nullptr, &fovStaging)));
    ctx->CopyResource(fovStaging.Get(), fov.Output());
    D3D11_MAPPED_SUBRESOURCE fovMap{};
    CHECK(SUCCEEDED(ctx->Map(fovStaging.Get(), 0, D3D11_MAP_READ, 0, &fovMap)));
    const auto* fovRow = static_cast<const uint8_t*>(fovMap.pData) + size_t(fovEyeH / 2) * fovMap.RowPitch;
    const uint8_t* leftSeam = fovRow + size_t(fovEyeW - 1) * 4;
    const uint8_t* rightSeam = fovRow + size_t(fovEyeW) * 4;
    CHECK(leftSeam[0] == 128 && leftSeam[1] == 128 && leftSeam[2] == 128);
    CHECK(rightSeam[0] == 0 && rightSeam[1] == 255 && rightSeam[2] == 0);
    ctx->Unmap(fovStaging.Get(), 0);

    // Non-finite / out-of-range foveaStart must be clamped safely without cross-eye bleed or crash,
    // and Init must reject zero dimensions or non-finite fovea.
    {
        rcs::Foveator badFov;
        CHECK(!badFov.Init(dev.Get(), 0, eyeH, fovEyeW, fovEyeH, 0.45f));
        CHECK(!badFov.Init(dev.Get(), eyeW, eyeH, fovEyeW, fovEyeH, std::numeric_limits<float>::quiet_NaN()));
        CHECK(!badFov.Squeeze(ctx.Get(), srcTex.Get(), starts));
        const float badStarts[2][2] = {{std::numeric_limits<float>::quiet_NaN(), -5.0f},
                                       {std::numeric_limits<float>::infinity(), 9.0f}};
        CHECK(fov.Squeeze(ctx.Get(), srcTex.Get(), badStarts));
        ctx->CopyResource(fovStaging.Get(), fov.Output());
        D3D11_MAPPED_SUBRESOURCE badMap{};
        CHECK(SUCCEEDED(ctx->Map(fovStaging.Get(), 0, D3D11_MAP_READ, 0, &badMap)));
        const auto* badRow = static_cast<const uint8_t*>(badMap.pData) + size_t(fovEyeH / 2) * badMap.RowPitch;
        const uint8_t* badLeftSeam = badRow + size_t(fovEyeW - 1) * 4;
        const uint8_t* badRightSeam = badRow + size_t(fovEyeW) * 4;
        CHECK(badLeftSeam[0] == 128 && badLeftSeam[1] == 128 && badLeftSeam[2] == 128);
        CHECK(badRightSeam[0] == 0 && badRightSeam[1] == 255 && badRightSeam[2] == 0);
        ctx->Unmap(fovStaging.Get(), 0);
    }

    auto verifyColorConvert = [&](bool tenBit) {
        rcs::ColorConverter conv;
        const uint32_t cw = fovEyeW * 2, ch = fovEyeH;
        CHECK(conv.Init(dev.Get(), cw, ch, tenBit));
        CHECK(conv.Convert(ctx.Get(), fov.Output()));

        D3D11_TEXTURE2D_DESC yd{};
        conv.Output()->GetDesc(&yd);
        CHECK(yd.Format == (tenBit ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12));
        yd.Usage = D3D11_USAGE_STAGING;
        yd.BindFlags = 0;
        yd.MiscFlags = 0;
        yd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        CHECK(SUCCEEDED(dev->CreateTexture2D(&yd, nullptr, &staging)));
        ctx->CopyResource(staging.Get(), conv.Output());
        ctx->Flush();

        D3D11_MAPPED_SUBRESOURCE map{};
        CHECK(SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map)));
        // BT.709 limited range expected:
        // Left eye gray (128/255 = 0.502): Y ~ 16 + 0.502*219 = 126
        // Right eye pure green (0,1,0): Y ~ 16 + 0.7152*219 = 172
        auto sampleY = [&](uint32_t x, uint32_t y) -> int {
            const uint8_t* row = static_cast<const uint8_t*>(map.pData) + size_t(y) * map.RowPitch;
            if (!tenBit) return row[x];
            const uint16_t* row16 = reinterpret_cast<const uint16_t*>(row);
            return int(row16[x] >> 8);
        };
        auto sampleUV = [&](uint32_t x, uint32_t y) -> std::pair<int, int> {
            const uint8_t* uvBase = static_cast<const uint8_t*>(map.pData) + size_t(ch + y / 2) * map.RowPitch;
            if (!tenBit) {
                return {uvBase[(x & ~1u)], uvBase[(x & ~1u) + 1]};
            }
            const uint16_t* uv16 = reinterpret_cast<const uint16_t*>(uvBase);
            return {int(uv16[(x & ~1u)] >> 8), int(uv16[(x & ~1u) + 1] >> 8)};
        };
        const int leftY = sampleY(fovEyeW / 2, fovEyeH / 2);
        const int rightY = sampleY(fovEyeW + fovEyeW / 2, fovEyeH / 2);
        const auto [leftU, leftV] = sampleUV(fovEyeW / 2, fovEyeH / 2);
        const auto [rightU, rightV] = sampleUV(fovEyeW + fovEyeW / 2, fovEyeH / 2);
        int leftU10 = 0, leftV10 = 0;
        if (tenBit) {
            const uint8_t* uvBase = static_cast<const uint8_t*>(map.pData) + size_t(ch + (fovEyeH / 2) / 2) * map.RowPitch;
            const uint16_t* uv16 = reinterpret_cast<const uint16_t*>(uvBase);
            leftU10 = int(uv16[((fovEyeW / 2) & ~1u)] >> 6);
            leftV10 = int(uv16[((fovEyeW / 2) & ~1u) + 1] >> 6);
        }
        ctx->Unmap(staging.Get(), 0);

        CHECK(leftY >= 120 && leftY <= 132);
        CHECK(leftU >= 124 && leftU <= 132 && leftV >= 124 && leftV <= 132);  // neutral gray
        if (tenBit) {
            // Exact ITU-R BT.709 10-bit neutral chroma is 512 (not 514 from 8-bit 128/255 scaling).
            CHECK(leftU10 >= 511 && leftU10 <= 513 && leftV10 >= 511 && leftV10 <= 513);
        }
        CHECK(rightY >= 166 && rightY <= 178);
        CHECK(rightU < 60 && rightV < 60);  // green chroma in BT.709 has low U and low V
    };

    verifyColorConvert(false);  // NV12
    verifyColorConvert(true);   // P010

    // ColorConverter boundary guards: null device/context/input, zero/odd dimensions, uninitialized Convert.
    {
        rcs::ColorConverter badConv;
        CHECK(!badConv.Init(nullptr, 64, 64, false));
        CHECK(!badConv.Init(dev.Get(), 0, 64, false));
        CHECK(!badConv.Init(dev.Get(), 64, 0, false));
        CHECK(!badConv.Init(dev.Get(), 63, 64, false));
        CHECK(!badConv.Init(dev.Get(), 64, 65, true));
        CHECK(!badConv.Convert(ctx.Get(), fov.Output()));
        rcs::ColorConverter okConv;
        CHECK(okConv.Init(dev.Get(), fovEyeW * 2, fovEyeH, false));
        CHECK(!okConv.Convert(nullptr, fov.Output()));
        CHECK(!okConv.Convert(ctx.Get(), nullptr));
    }

    // Task 4.2: D3D11 proof that asymmetric-FOV unsnapped fovea introduces subpixel bilinear blur on 1px checkerboard,
    // while SnapFoveaOriginToEvenPixels eliminates bilinear softening and preserves exact 2x2 chroma phase parity.
    {
        constexpr uint32_t kEyeW = 256, kEyeH = 256, kFullW = kEyeW * 2;
        constexpr float kF = 0.50f, kPeriphery = 0.35f;
        const uint32_t encEyeW = rcs::Foveator::EncodedSize(kEyeW, kF, kPeriphery);
        const uint32_t encEyeH = rcs::Foveator::EncodedSize(kEyeH, kF, kPeriphery);
        const float sX = (float(encEyeW) / kEyeW - kF) / (1.0f - kF);
        const float sY = (float(encEyeH) / kEyeH - kF) / (1.0f - kF);

        std::vector<uint8_t> gridPx(size_t(kFullW) * kEyeH * 4);
        for (uint32_t y = 0; y < kEyeH; y++) {
            for (uint32_t x = 0; x < kFullW; x++) {
                uint8_t* p = &gridPx[(size_t(y) * kFullW + x) * 4];
                const uint32_t ex = x < kEyeW ? x : (x - kEyeW);
                const uint8_t v = ((ex ^ y) & 1u) ? 255 : 0;
                p[0] = p[1] = p[2] = v;
                p[3] = 255;
            }
        }
        D3D11_TEXTURE2D_DESC gridTd = td;
        gridTd.Width = kFullW;
        gridTd.Height = kEyeH;
        D3D11_SUBRESOURCE_DATA gridInit{gridPx.data(), kFullW * 4, 0};
        ComPtr<ID3D11Texture2D> gridTex;
        CHECK(SUCCEEDED(dev->CreateTexture2D(&gridTd, &gridInit, &gridTex)));

        rcs::Foveator gridFov;
        CHECK(gridFov.Init(dev.Get(), kEyeW, kEyeH, encEyeW, encEyeH, kF));

        const float asymFov[4] = {1.0f, 0.9f, 0.95f, 1.1f};
        float rawStart[2] = {};
        rc::FoveaSquare(asymFov, nullptr, kF, false, rawStart);

        auto measureInterior = [&](const float st[2][2], bool checkExact, int shiftX, int shiftY) {
            CHECK(gridFov.Squeeze(ctx.Get(), gridTex.Get(), st));
            D3D11_TEXTURE2D_DESC sd{};
            gridFov.Output()->GetDesc(&sd);
            sd.Usage = D3D11_USAGE_STAGING;
            sd.BindFlags = 0;
            sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> stg;
            CHECK(SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &stg)));
            ctx->CopyResource(stg.Get(), gridFov.Output());
            ctx->Flush();
            D3D11_MAPPED_SUBRESOURCE mp{};
            CHECK(SUCCEEDED(ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &mp)));
            const float denomX = kF + (1.0f - kF) * sX;
            const float denomY = kF + (1.0f - kF) * sY;
            const int xLo = int(std::ceil((st[0][0] * sX / denomX) * encEyeW)) + 4;
            const int xHi = int(std::floor(((st[0][0] * sX + kF) / denomX) * encEyeW)) - 4;
            const int yLo = int(std::ceil((st[0][1] * sY / denomY) * encEyeH)) + 4;
            const int yHi = int(std::floor(((st[0][1] * sY + kF) / denomY) * encEyeH)) - 4;
            int mixed = 0, exactMismatch = 0;
            for (int y = yLo; y <= yHi; y++) {
                const uint8_t* row = static_cast<const uint8_t*>(mp.pData) + size_t(y) * mp.RowPitch;
                for (int x = xLo; x <= xHi; x++) {
                    const uint8_t got = row[size_t(x) * 4];
                    if (got > 8 && got < 247) mixed++;
                    if (checkExact) {
                        const uint8_t want = (((x + shiftX) ^ (y + shiftY)) & 1) ? 255 : 0;
                        if (got != want) exactMismatch++;
                    }
                }
            }
            ctx->Unmap(stg.Get(), 0);
            return std::pair<int, int>{mixed, exactMismatch};
        };

        const float rawStarts[2][2] = {{rawStart[0], rawStart[1]}, {rawStart[0], rawStart[1]}};
        const auto [unsnappedMixed, unusedMismatch] = measureInterior(rawStarts, false, 0, 0);
        (void)unusedMismatch;
        CHECK(unsnappedMixed > 100);  // proves raw asymmetric fovea blurs 1px detail without grid snap

        const float snapX = rc::SnapFoveaOriginToEvenPixels(rawStart[0], kF, sX, kEyeW);
        const float snapY = rc::SnapFoveaOriginToEvenPixels(rawStart[1], kF, sY, kEyeH);
        const int shiftX = int(std::lround(double(snapX) * (1.0 - sX) * kEyeW));
        const int shiftY = int(std::lround(double(snapY) * (1.0 - sY) * kEyeH));
        CHECK((shiftX & 1) == 0 && (shiftY & 1) == 0);
        const float snappedStarts[2][2] = {{snapX, snapY}, {snapX, snapY}};
        const auto [snappedMixed, snappedMismatch] = measureInterior(snappedStarts, true, shiftX, shiftY);
        CHECK(snappedMixed == 0 && snappedMismatch == 0);
    }
    // Convert caches an input SRV on the YUV texture. Destroying the converter
    // without releasing that cache leaves NVIDIA driver threads behind, and a
    // desktop stream creates a fresh converter on every start.
    auto processThreads = []() -> int {
        HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
        THREADENTRY32 te{};
        te.dwSize = sizeof(te);
        int n = 0;
        if (Thread32First(snap, &te)) {
            do {
                if (te.th32OwnerProcessID == GetCurrentProcessId()) ++n;
            } while (Thread32Next(snap, &te));
        }
        if (snap != INVALID_HANDLE_VALUE) CloseHandle(snap);
        return n;
    };
    {
        rcs::ColorConverter warm;
        CHECK(warm.Init(dev.Get(), fovEyeW * 2, fovEyeH, false));
        CHECK(warm.Convert(ctx.Get(), fov.Output()));
    }
    const int threadsBefore = processThreads();
    for (int i = 0; i < 3; ++i) {
        rcs::ColorConverter conv;
        CHECK(conv.Init(dev.Get(), fovEyeW * 2, fovEyeH, true));
        CHECK(conv.Convert(ctx.Get(), fov.Output()));
    }
    Sleep(150);
    const int threadsAfter = processThreads();
    CHECK(threadsAfter - threadsBefore < 20);
    std::printf("streamer ColorConverter teardown threads before=%d after=%d\n", threadsBefore, threadsAfter);
    {
        rcs::Foveator warm;
        CHECK(warm.Init(dev.Get(), eyeW, eyeH, fovEyeW, fovEyeH, 0.45f, true));
        CHECK(warm.Squeeze(ctx.Get(), srcTex.Get(), starts));
    }
    const int fovThreadsBefore = processThreads();
    for (int i = 0; i < 3; ++i) {
        rcs::Foveator cycle;
        CHECK(cycle.Init(dev.Get(), eyeW, eyeH, fovEyeW, fovEyeH, 0.45f, true));
        CHECK(cycle.Squeeze(ctx.Get(), srcTex.Get(), starts));
    }
    Sleep(150);
    const int fovThreadsAfter = processThreads();
    CHECK(fovThreadsAfter - fovThreadsBefore < 20);
    std::printf("streamer Foveator teardown threads before=%d after=%d\n", fovThreadsBefore, fovThreadsAfter);
    std::printf("streamer D3D11 Foveator + ColorConverter (NV12 & P010) + 1px fovea grid: ok\n");
}

void TestRealGpuSharedTypelessVrTexture() {
    ComPtr<ID3D11DeviceContext> ctx;
    auto adapter = rcs::PreferredAdapter();
    auto dev = adapter ? rcs::CreateDevice(adapter.Get(), &ctx) : ComPtr<ID3D11Device>{};
    CHECK(dev != nullptr);
    if (!dev) return;

    constexpr UINT width = 1024, height = 512;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = width;
    td.Height = height;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R10G10B10A2_TYPELESS;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    ComPtr<ID3D11Texture2D> source;
    CHECK(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &source)));

    ComPtr<IDXGIResource1> resource;
    CHECK(SUCCEEDED(source.As(&resource)));
    HANDLE handle = nullptr;
    CHECK(SUCCEEDED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                L"Local\\RinCastTestTypeless", &handle)));
    ComPtr<ID3D11Device1> device1;
    ComPtr<ID3D11Texture2D> opened;
    if (SUCCEEDED(dev.As(&device1)) && handle) {
        CHECK(SUCCEEDED(device1->OpenSharedResource1(handle, IID_PPV_ARGS(&opened))));
    }
    CloseHandle(handle);

    ComPtr<IDXGIKeyedMutex> mutex;
    source.As(&mutex);
    CHECK(mutex != nullptr);
    if (mutex) CHECK(SUCCEEDED(mutex->AcquireSync(0, 100)));

    rcs::Foveator fov;
    CHECK(fov.Init(dev.Get(), width / 2, height, width / 2, height, 0.45f, true));
    const float starts[2][2] = {{0.275f, 0.275f}, {0.275f, 0.275f}};
    CHECK(fov.Squeeze(ctx.Get(), source.Get(), starts));
    rcs::ColorConverter conv;
    CHECK(conv.Init(dev.Get(), width, height, true, true));
    CHECK(conv.Convert(ctx.Get(), fov.Output()));
    if (mutex) CHECK(SUCCEEDED(mutex->ReleaseSync(0)));
}

void TestClassifyAcquireAbandoned() {
    HRESULT hr = S_OK;
    CHECK(rcvr::ClassifyAcquire(S_OK, &hr) == rcvr::KeyedAcquire::Acquired);
    CHECK(rcvr::ClassifyAcquire(HRESULT(0x80), &hr) == rcvr::KeyedAcquire::Abandoned);
    CHECK(rcvr::ClassifyAcquire(HRESULT(0x81), &hr) == rcvr::KeyedAcquire::Abandoned);
    CHECK(rcvr::ClassifyAcquire(HRESULT(0x82), &hr) == rcvr::KeyedAcquire::Abandoned);
    CHECK(rcvr::ClassifyAcquire(HRESULT(0x83), &hr) == rcvr::KeyedAcquire::Abandoned);
    CHECK(rcvr::KeyedAcquireOwns(rcvr::KeyedAcquire::Abandoned));
    CHECK(!rcvr::KeyedAcquireOwns(rcvr::KeyedAcquire::TimedOut));
    volatile LONG state = rcvr::kSlotReading;
    rcvr::ReleaseReadingSlot(&state);
    CHECK(state == rcvr::kSlotFree);
    state = rcvr::kSlotReady;
    rcvr::ReleaseReadingSlot(&state);
    CHECK(state == rcvr::kSlotReady);
    // Encoder gate stall self-heal threshold (3 s) + cooldown (10 s) + reset on acquire.
    constexpr int64_t kSec = 1'000'000'000LL;
    int64_t firstBlocked = 0, lastTrigger = 0, blockedMs = 0;
    uint32_t drops = 0;
    CHECK(!rcs::NoteVrEncoderGateTimeout(10 * kSec, firstBlocked, lastTrigger, drops, &blockedMs));
    CHECK(!rcs::NoteVrEncoderGateTimeout(12 * kSec, firstBlocked, lastTrigger, drops, &blockedMs));
    CHECK(rcs::NoteVrEncoderGateTimeout(13 * kSec, firstBlocked, lastTrigger, drops, &blockedMs));
    CHECK(blockedMs == 3000 && drops == 3);
    CHECK(!rcs::NoteVrEncoderGateTimeout(16 * kSec, firstBlocked, lastTrigger, drops, &blockedMs));
    rcs::ResetVrEncoderGateTimeout(firstBlocked, drops);
    CHECK(firstBlocked == 0 && drops == 0);
    CHECK(!rcs::NoteVrEncoderGateTimeout(24 * kSec, firstBlocked, lastTrigger, drops, &blockedMs));
    CHECK(rcs::NoteVrEncoderGateTimeout(27 * kSec, firstBlocked, lastTrigger, drops, &blockedMs));
    // A clock that steps backwards after a trigger must not suppress the next self-heal forever.
    int64_t rbFirst = 10 * kSec, rbLast = 27 * kSec, rbBlockedMs = 0;
    uint32_t rbDrops = 0;
    CHECK(rcs::NoteVrEncoderGateTimeout(14 * kSec, rbFirst, rbLast, rbDrops, &rbBlockedMs));
    CHECK(rbLast == 14 * kSec);
    std::printf("keyed mutex abandoned classification, reading-slot release, and gate self-heal: ok\n");
}

void TestAcquireKeyedDeadline() {
    ComPtr<ID3D11DeviceContext> ctxA, ctxB;
    auto adapter = rcs::PreferredAdapter();
    auto devA = adapter ? rcs::CreateDevice(adapter.Get(), &ctxA) : ComPtr<ID3D11Device>{};
    auto devB = adapter ? rcs::CreateDevice(adapter.Get(), &ctxB) : ComPtr<ID3D11Device>{};
    CHECK(devA != nullptr && devB != nullptr);
    if (!devA || !devB) return;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = 64;
    td.Height = 64;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    ComPtr<ID3D11Texture2D> source;
    CHECK(SUCCEEDED(devA->CreateTexture2D(&td, nullptr, &source)));
    if (!source) return;

    ComPtr<IDXGIResource1> resource;
    CHECK(SUCCEEDED(source.As(&resource)));
    HANDLE handle = nullptr;
    CHECK(SUCCEEDED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                L"Local\\RinCastTestKeyedDeadline", &handle)));
    ComPtr<ID3D11Device1> device1;
    ComPtr<ID3D11Texture2D> opened;
    CHECK(SUCCEEDED(devB.As(&device1)));
    if (device1 && handle) CHECK(SUCCEEDED(device1->OpenSharedResource1(handle, IID_PPV_ARGS(&opened))));
    if (handle) CloseHandle(handle);
    CHECK(opened != nullptr);
    if (!opened) return;

    ComPtr<IDXGIKeyedMutex> holder, waiter;
    source.As(&holder);
    opened.As(&waiter);
    CHECK(holder && waiter);
    if (!holder || !waiter) return;

    CHECK(rcvr::AcquireKeyed(waiter.Get(), 100));
    CHECK(SUCCEEDED(waiter->ReleaseSync(0)));

    CHECK(SUCCEEDED(holder->AcquireSync(0, 1000)));
    const int64_t t0 = rcvr::QpcNowNs();
    HRESULT hr = S_OK;
    const rcvr::KeyedAcquire timed = rcvr::AcquireKeyedResult(waiter.Get(), 100, &hr);
    const double waitedMs = double(rcvr::QpcNowNs() - t0) / 1e6;
    CHECK(timed == rcvr::KeyedAcquire::TimedOut);
    CHECK(static_cast<DWORD>(hr) == WAIT_TIMEOUT);
    CHECK(waitedMs >= 90.0 && waitedMs < 250.0);

    const int64_t tZero = rcvr::QpcNowNs();
    CHECK(!rcvr::AcquireKeyed(waiter.Get(), 0));
    CHECK(double(rcvr::QpcNowNs() - tZero) / 1e6 < 20.0);
    CHECK(SUCCEEDED(holder->ReleaseSync(0)));

    CHECK(rcvr::AcquireKeyed(waiter.Get(), 100));
    CHECK(SUCCEEDED(waiter->ReleaseSync(0)));
    std::printf("AcquireKeyed deadline (100 ms timeout, timeout 0 immediate): ok (held wait %.1f ms)\n", waitedMs);
}

void TestVrDeviceGateBudget() {
    std::timed_mutex gate;
    const int64_t freeStart = rcvr::QpcNowNs();
    CHECK(rcs::TryLockVrDeviceGate(gate, 100));
    const double freeLockMs = double(rcvr::QpcNowNs() - freeStart) / 1e6;
    CHECK(freeLockMs < 5.0);
    gate.unlock();

    std::atomic<bool> releaseGate{false};
    std::thread holder([&] {
        CHECK(gate.try_lock());
        while (!releaseGate.load(std::memory_order_acquire)) Sleep(1);
        gate.unlock();
    });
    Sleep(20);
    const int64_t gateWaitStart = rcvr::QpcNowNs();
    CHECK(!rcs::TryLockVrDeviceGate(gate, 100));
    const double gateWaitMs = double(rcvr::QpcNowNs() - gateWaitStart) / 1e6;
    CHECK(gateWaitMs >= 90.0 && gateWaitMs < 250.0);
    releaseGate.store(true, std::memory_order_release);
    holder.join();
    CHECK(rcs::TryLockVrDeviceGate(gate, 100));
    gate.unlock();

    ComPtr<ID3D11DeviceContext> ctxA, ctxB;
    auto adapter = rcs::PreferredAdapter();
    auto devA = adapter ? rcs::CreateDevice(adapter.Get(), &ctxA) : ComPtr<ID3D11Device>{};
    auto devB = adapter ? rcs::CreateDevice(adapter.Get(), &ctxB) : ComPtr<ID3D11Device>{};
    CHECK(devA != nullptr && devB != nullptr);
    if (!devA || !devB) return;

    D3D11_TEXTURE2D_DESC td{};
    td.Width = 64;
    td.Height = 64;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;
    ComPtr<ID3D11Texture2D> source;
    CHECK(SUCCEEDED(devA->CreateTexture2D(&td, nullptr, &source)));
    if (!source) return;

    ComPtr<IDXGIResource1> resource;
    CHECK(SUCCEEDED(source.As(&resource)));
    HANDLE handle = nullptr;
    CHECK(SUCCEEDED(resource->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                                                L"Local\\RinCastTestVrDeviceGate", &handle)));
    ComPtr<ID3D11Device1> device1;
    ComPtr<ID3D11Texture2D> opened;
    CHECK(SUCCEEDED(devB.As(&device1)));
    if (device1 && handle) CHECK(SUCCEEDED(device1->OpenSharedResource1(handle, IID_PPV_ARGS(&opened))));
    if (handle) CloseHandle(handle);
    CHECK(opened != nullptr);
    if (!opened) return;

    ComPtr<IDXGIKeyedMutex> holderMutex, waiter;
    source.As(&holderMutex);
    opened.As(&waiter);
    CHECK(holderMutex && waiter);
    if (!holderMutex || !waiter) return;

    const int64_t normalStart = rcvr::QpcNowNs();
    rcs::VrKeyedGateAcquire normal = rcs::AcquireKeyedWithGate(gate, waiter.Get(), 100);
    const double normalMs = double(rcvr::QpcNowNs() - normalStart) / 1e6;
    CHECK(normal.gateHeld && normal.acquired);
    CHECK(normalMs < 20.0);
    CHECK(SUCCEEDED(waiter->ReleaseSync(0)));
    gate.unlock();

    CHECK(SUCCEEDED(holderMutex->AcquireSync(0, 1000)));
    const int64_t heldStart = rcvr::QpcNowNs();
    rcs::VrKeyedGateAcquire timed = rcs::AcquireKeyedWithGate(gate, waiter.Get(), 100);
    const double heldMs = double(rcvr::QpcNowNs() - heldStart) / 1e6;
    CHECK(timed.gateHeld && !timed.acquired);
    CHECK(heldMs >= 90.0 && heldMs < 250.0);
    gate.unlock();
    CHECK(SUCCEEDED(holderMutex->ReleaseSync(0)));

    rcs::VrKeyedGateAcquire recovered = rcs::AcquireKeyedWithGate(gate, waiter.Get(), 100);
    CHECK(recovered.gateHeld && recovered.acquired);
    CHECK(SUCCEEDED(waiter->ReleaseSync(0)));
    gate.unlock();

    std::atomic<bool> releaseHeldGate{false};
    std::thread gateHolder([&] {
        CHECK(gate.try_lock());
        while (!releaseHeldGate.load(std::memory_order_acquire)) Sleep(1);
        gate.unlock();
    });
    Sleep(20);
    const int64_t blockedStart = rcvr::QpcNowNs();
    rcs::VrKeyedGateAcquire blocked = rcs::AcquireKeyedWithGate(gate, waiter.Get(), 100);
    const double blockedMs = double(rcvr::QpcNowNs() - blockedStart) / 1e6;
    CHECK(!blocked.gateHeld && !blocked.acquired);
    CHECK(blockedMs >= 90.0 && blockedMs < 250.0);
    CHECK(rcvr::AcquireKeyed(waiter.Get(), 0));
    CHECK(SUCCEEDED(waiter->ReleaseSync(0)));
    releaseHeldGate.store(true, std::memory_order_release);
    gateHolder.join();

    rcs::VrKeyedGateAcquire afterGate = rcs::AcquireKeyedWithGate(gate, waiter.Get(), 100);
    CHECK(afterGate.gateHeld && afterGate.acquired);
    CHECK(SUCCEEDED(waiter->ReleaseSync(0)));
    gate.unlock();

    std::printf("VR device gate (uncontended %.3f ms, gate timeout %.1f ms, held mutex %.1f ms, recover): ok\n",
                freeLockMs, gateWaitMs, heldMs);
}

void TestRealGpuFoveatorHalfTexel() {
    ComPtr<ID3D11DeviceContext> ctx;
    auto dev = CreateHardwareOrWarpDevice(ctx);
    CHECK(dev != nullptr);
    if (!dev) return;
    constexpr uint32_t eyeW = 512, eyeH = 8, fullW = eyeW * 2;
    std::vector<uint8_t> pixels(size_t(fullW) * eyeH * 4, 0);
    for (uint32_t y = 0; y < eyeH; y++) {
        for (uint32_t x = 0; x < fullW; x++) {
            uint8_t value = 255;
            if (x == eyeW - 2) value = 200;
            if (x == eyeW - 1) value = 40;
            if (x == eyeW) value = 240;
            if (x == eyeW + 1) value = 80;
            uint8_t* px = &pixels[(size_t(y) * fullW + x) * 4];
            px[0] = px[1] = px[2] = value;
            px[3] = 255;
        }
    }
    D3D11_TEXTURE2D_DESC td{};
    td.Width = fullW;
    td.Height = eyeH;
    td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.Usage = D3D11_USAGE_IMMUTABLE;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    D3D11_SUBRESOURCE_DATA init{pixels.data(), fullW * 4, 0};
    ComPtr<ID3D11Texture2D> source;
    CHECK(SUCCEEDED(dev->CreateTexture2D(&td, &init, &source)));
    rcs::Foveator fov;
    CHECK(fov.Init(dev.Get(), eyeW, eyeH, eyeW, eyeH, 0.f));
    const float starts[2][2] = {};
    CHECK(fov.Squeeze(ctx.Get(), source.Get(), starts));
    D3D11_TEXTURE2D_DESC desc{};
    fov.Output()->GetDesc(&desc);
    desc.Usage = D3D11_USAGE_STAGING;
    desc.BindFlags = 0;
    desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    CHECK(SUCCEEDED(dev->CreateTexture2D(&desc, nullptr, &staging)));
    ctx->CopyResource(staging.Get(), fov.Output());
    D3D11_MAPPED_SUBRESOURCE map{};
    CHECK(SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map)));
    const auto* row = static_cast<const uint8_t*>(map.pData) + size_t(eyeH / 2) * map.RowPitch;
    const int left = row[size_t(eyeW - 1) * 4];
    const int right = row[size_t(eyeW) * 4];
    ctx->Unmap(staging.Get(), 0);
    CHECK(std::abs(left - 60) <= 8);
    CHECK(std::abs(right - 215) <= 8);
    if (std::abs(left - 60) > 8 || std::abs(right - 215) > 8)
        std::printf("FAIL: foveator eye edges were %d/%d, expected 60/215 within 8\n", left, right);
    else std::printf("PASS: real D3D11 foveator preserves both half-texel eye edges\n");
}

void TestVrDiagMath() {
    // 1. VisitDiagRing: uint32_t wraparound (end=3, count=8, cap=64 -> 59..63, 0..2).
    std::vector<uint32_t> wrapped;
    rcs::VisitDiagRing(3u, 8u, 64u, [&](uint32_t idx) { wrapped.push_back(idx); });
    CHECK((wrapped == std::vector<uint32_t>{59u, 60u, 61u, 62u, 63u, 0u, 1u, 2u}));

    // Edge cases: count == 0, capacity == 0, count > capacity clamped to capacity.
    std::vector<uint32_t> emptyVisits;
    rcs::VisitDiagRing(10u, 0u, 64u, [&](uint32_t idx) { emptyVisits.push_back(idx); });
    rcs::VisitDiagRing(10u, 4u, 0u, [&](uint32_t idx) { emptyVisits.push_back(idx); });
    CHECK(emptyVisits.empty());

    std::vector<uint32_t> clamped;
    rcs::VisitDiagRing(2u, 10u, 4u, [&](uint32_t idx) { clamped.push_back(idx); });
    CHECK((clamped == std::vector<uint32_t>{2u, 3u, 0u, 1u}));

    // 2. ElapsedPositiveNs: preserves precision above 2^53 and guards clock skew/zero.
    const uint64_t sinceBig = uint64_t(1e16);
    const int64_t nowBig = int64_t(sinceBig + 1500ULL);
    CHECK(rcs::ElapsedPositiveNs(nowBig, sinceBig) == 1500.0);
    CHECK(rcs::ElapsedPositiveNs(int64_t(sinceBig + 1ULL), sinceBig) == 1.0);
    CHECK(rcs::ElapsedPositiveNs(int64_t(sinceBig - 10ULL), sinceBig) == 0.0);
    CHECK(rcs::ElapsedPositiveNs(1000, 2000ULL) == 0.0);
    CHECK(rcs::ElapsedPositiveNs(1000, 0ULL) == 0.0);
    CHECK(rcs::ElapsedPositiveNs(0, 100ULL) == 0.0);
    CHECK(rcs::ElapsedPositiveNs(-500, 100ULL) == 0.0);

    // 3. BoundedConvertedCount: prevents uint32_t underflow when bridge > given.
    CHECK(rcs::BoundedConvertedCount(5u, 6u) == 0u);
    CHECK(rcs::BoundedConvertedCount(0u, 1u) == 0u);
    CHECK(rcs::BoundedConvertedCount(5u, 5u) == 0u);
    CHECK(rcs::BoundedConvertedCount(10u, 3u) == 7u);

    rcs::HeadMotionState motion;
    const float stillPos[3] = {0.f, 1.6f, 0.f};
    const float stillOri[4] = {0.f, 0.f, 0.f, 1.f};
    const float zero[3] = {};
    rcs::HeadMotionSample missing = rcs::SampleHeadMotion(motion, false, stillPos, stillOri, zero, zero, 1'000'000);
    CHECK(!missing.valid);
    CHECK(!motion.havePrev);

    rcs::HeadMotionSample first = rcs::SampleHeadMotion(motion, true, stillPos, stillOri, zero, zero, 1'000'000'000);
    CHECK(first.valid);
    CHECK(!first.linKnown);
    CHECK(first.moveCm == 0.f);

    const float stood[3] = {0.f, 1.75f, 0.f};
    rcs::HeadMotionSample sitStand =
        rcs::SampleHeadMotion(motion, true, stood, stillOri, zero, zero, 1'100'000'000);
    CHECK(sitStand.valid && sitStand.linKnown);
    CHECK(sitStand.moveCm > 14.f && sitStand.moveCm < 16.f);
    CHECK(sitStand.linCmS > 140.f && sitStand.linCmS < 160.f);

    const float walked[3] = {0.f, 1.75f, -0.20f};
    rcs::HeadMotionSample forward =
        rcs::SampleHeadMotion(motion, true, walked, stillOri, zero, zero, 1'200'000'000);
    CHECK(forward.moveCm > 19.f && forward.moveCm < 21.f);
    CHECK(forward.linCmS > 190.f && forward.linCmS < 210.f);

    const float reportedLin[3] = {0.f, 0.f, -1.f};
    rcs::HeadMotionSample reported =
        rcs::SampleHeadMotion(motion, true, walked, stillOri, reportedLin, zero, 1'210'000'000);
    CHECK(reported.linKnown);
    CHECK(reported.linCmS > 99.f && reported.linCmS < 101.f);
    // A tracking loss breaks the baseline: the first pose after it is not a movement measurement.
    const float walkedFar[3] = {0.f, 1.75f, -1.20f};
    rcs::HeadMotionSample lost =
        rcs::SampleHeadMotion(motion, false, walkedFar, stillOri, zero, zero, 1'220'000'000);
    CHECK(!lost.valid && !motion.havePrev);
    rcs::HeadMotionSample afterLoss =
        rcs::SampleHeadMotion(motion, true, walkedFar, stillOri, zero, zero, 1'230'000'000);
    CHECK(afterLoss.valid && afterLoss.moveCm == 0.f && !afterLoss.linKnown);
    // A NaN sample is rejected and must not poison the baseline for later frames.
    const float nanPos[3] = {0.f, std::numeric_limits<float>::quiet_NaN(), 0.f};
    rcs::HeadMotionSample poisonedMotion =
        rcs::SampleHeadMotion(motion, true, nanPos, stillOri, zero, zero, 1'240'000'000);
    CHECK(!poisonedMotion.valid && !motion.havePrev);
    rcs::HeadMotionSample afterPoison =
        rcs::SampleHeadMotion(motion, true, walkedFar, stillOri, zero, zero, 1'250'000'000);
    CHECK(afterPoison.valid && afterPoison.moveCm == 0.f);
    std::printf("streamer vr_diag_math (ring wrap, 64-bit ns, bounded count, head motion): ok\n");
}

class MockEncoder final : public rcs::VideoEncoder {
   public:
    bool Init(ID3D11Device* /*device*/, const rcs::EncoderConfig& config) override {
        m_config = config;
        lastBitrateKbps = config.bitrateKbps;
        return true;
    }
    bool Encode(ID3D11Texture2D* /*input*/, bool forceKeyframe, rcs::EncodedFrame& out) override {
        out.keyframe = forceKeyframe;
        out.timestamp = ++nextTimestamp;
        out.data.assign(framePayloadBytes, uint8_t(out.timestamp & 0xFF));
        encodedCount++;
        return true;
    }
    void SetBitrate(uint32_t kbps) override {
        lastBitrateKbps = kbps;
        bitrateUpdates.push_back(kbps);
    }
    void OnOversizeKeyframe() override { oversizeKeyframeCalls++; }
    const char* Name() const override { return "MockEncoder"; }
    bool InvalidateAfter(uint64_t timestamp) override {
        invalidatedTimestamps.push_back(timestamp);
        return allowInvalidate;
    }

    size_t framePayloadBytes = 4096;
    uint64_t nextTimestamp = 0;
    uint32_t encodedCount = 0;
    uint32_t lastBitrateKbps = 0;
    int oversizeKeyframeCalls = 0;
    bool allowInvalidate = false;
    std::vector<uint32_t> bitrateUpdates;
    std::vector<uint64_t> invalidatedTimestamps;
};

struct SenderLoopbackPair {
    struct FrameWireStats {
        uint32_t dataFrags = 0;
        uint32_t parityFrags = 0;
        uint16_t declaredCount = 0;
        std::set<uint8_t> fecGroups;
    };

    rc::UdpSocket tx, rx;
    std::unique_ptr<rc::Connection> sendConn, recvConn;
    std::unique_ptr<rc::VideoReassembler> reasm;
    std::thread reader;
    std::atomic<bool> stop{false};
    std::mutex mutex;
    std::map<uint32_t, FrameWireStats> wireStats;
    std::vector<rc::ReceivedFrame> frames;

    bool Open(size_t maxDatagram = rc::kMaxDatagramLan) {
        rc::NetInit();
        if (!tx.Open(0) || !rx.Open(0)) return false;
        tx.SetBuffers(8 << 20, 1 << 20);
        rx.SetBuffers(1 << 20, 8 << 20);
        auto client = rc::crypto::KeyPair::Generate();
        auto server = rc::crypto::KeyPair::Generate();
        const std::string ctx = "r1-sender";
        auto ck = rc::crypto::DeriveSessionKeys(client.secretKey, server.publicKey, client.publicKey,
                                                server.publicKey, ctx);
        auto sk = rc::crypto::DeriveSessionKeys(server.secretKey, client.publicKey, client.publicKey,
                                                server.publicKey, ctx);
        sendConn = std::make_unique<rc::Connection>(&tx, rc::NetAddress{0x7F000001, rx.LocalPort()}, 77, sk, true,
                                                    maxDatagram);
        recvConn = std::make_unique<rc::Connection>(&rx, rc::NetAddress{0x7F000001, tx.LocalPort()}, 77, ck, false,
                                                    maxDatagram);
        reasm = std::make_unique<rc::VideoReassembler>([this](rc::ReceivedFrame&& f) {
            std::lock_guard lock(mutex);
            frames.push_back(std::move(f));
        });
        recvConn->SetPacketHandler([this](rc::PacketType t, const uint8_t* d, size_t n) {
            if (t == rc::PacketType::Video && n >= sizeof(rc::VideoFragmentHeader)) {
                rc::VideoFragmentHeader h{};
                std::memcpy(&h, d, sizeof(h));
                {
                    std::lock_guard lock(mutex);
                    auto& ws = wireStats[h.frameIndex];
                    ws.dataFrags++;
                    ws.declaredCount = h.fragmentCount;
                    ws.fecGroups.insert(h.fecGroupSize);
                }
                reasm->HandleFragment(d, n);
            } else if (t == rc::PacketType::VideoParity && n >= sizeof(rc::VideoParityHeader)) {
                rc::VideoParityHeader ph{};
                std::memcpy(&ph, d, sizeof(ph));
                {
                    std::lock_guard lock(mutex);
                    auto& ws = wireStats[ph.frameIndex];
                    ws.parityFrags++;
                    ws.fecGroups.insert(ph.fecGroupSize);
                }
                reasm->HandleParity(d, n);
            }
        });
        return true;
    }

    void Start() {
        reader = std::thread([this] {
            std::vector<uint8_t> buf(2048);
            rc::NetAddress from;
            while (!stop.load()) {
                const int n = rx.RecvFrom(buf.data(), buf.size(), from, 10);
                if (n <= 0) {
                    recvConn->Tick(rc::NowNs());
                    continue;
                }
                recvConn->HandleDatagram(buf.data(), size_t(n), from);
            }
        });
    }

    bool WaitForAll(uint64_t expectedPackets, size_t expectedFrames, int timeoutMs = 2000) {
        const int64_t deadline = rc::NowNs() + int64_t(timeoutMs) * 1'000'000LL;
        while (rc::NowNs() < deadline) {
            const uint64_t gotPkts = recvConn->Stats().packetsReceived;
            size_t gotFrames = 0;
            {
                std::lock_guard lock(mutex);
                gotFrames = frames.size();
            }
            if (gotPkts >= expectedPackets && gotFrames >= expectedFrames) return true;
            rc::SleepMs(5);
        }
        return false;
    }

    void Stop() {
        stop = true;
        if (reader.joinable()) reader.join();
    }

    ~SenderLoopbackPair() { Stop(); }
};

void TestVideoSenderLiveAndFeedback() {
    // The legacy exact-target assertions below were written when the two default-on network
    // knobs (video_sender.cpp) were opt-in: pin them off for this function only.
    ScopedEnv fecPin("RINCAST_FEC_JOINT_BUDGET", "0");
    ScopedEnv pacingPin("RINCAST_QUEUE_PACING", "0");
    const size_t maxHdr = std::max(sizeof(rc::VideoFragmentHeader), sizeof(rc::VideoParityHeader));
    rc::VrFrameMetadata meta{};

    // (a) Burst mode (paceMode=3) + capKbps > 0: WireCeiling triggers MockEncoder::SetBitrate,
    //     BeginFrame recovery uses InvalidateAfter, and concurrent OnFeedback FEC switches
    //     produce per-frame datagram counts self-consistent with a single FEC snapshot.
    {
        SenderLoopbackPair loop;
        CHECK(loop.Open());
        loop.Start();

        const size_t fragPayload = loop.sendConn->MaxPayload() - maxHdr;
        const size_t dataFragsPerFrame = 20;
        const size_t encBytes = dataFragsPerFrame * fragPayload - 2 - sizeof(meta);

        MockEncoder enc;
        rcs::EncoderConfig ec{};
        ec.bitrateKbps = 100'000;
        CHECK(enc.Init(nullptr, ec));
        enc.framePayloadBytes = encBytes;
        enc.allowInvalidate = true;

        rcs::VideoSender sender(loop.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000,
                                /*fecPercent=*/5, /*adaptive=*/true);
        sender.SetPacingMode(3, 1'000'000);
        CHECK(sender.TargetBitrateKbps() == 100'000);

        uint32_t appliedKbps = ec.bitrateKbps;
        auto pushFrame = [&](bool expectKeyframe, bool expectRecovery) {
            const uint32_t target = sender.TargetBitrateKbps();
            if (target != appliedKbps) {
                enc.SetBitrate(target);
                appliedKbps = target;
            }
            const bool kf = sender.BeginFrame(enc);
            CHECK(kf == expectKeyframe);
            rcs::EncodedFrame ef{};
            CHECK(enc.Encode(nullptr, kf, ef));
            const bool rec = sender.TakeRecovery();
            CHECK(rec == expectRecovery);
            sender.Send(ef, &meta, sizeof(meta), 0, 1.0, rec);
        };

        CHECK(sender.WantsFrame() == true);
        pushFrame(true, false);  // frame 1 (keyframe)
        const uint32_t targetAfterFrame1 = sender.TargetBitrateKbps();
        CHECK(targetAfterFrame1 < 100'000 && targetAfterFrame1 >= 50'000);

        CHECK(sender.WantsFrame() == false);
        pushFrame(false, false);  // frame 2 -> triggers MockEncoder::SetBitrate via WireCeiling
        CHECK(!enc.bitrateUpdates.empty());
        CHECK(enc.lastBitrateKbps == targetAfterFrame1);
        pushFrame(false, false);  // frame 3

        // Loss recovery request pointing at frame 2 -> BeginFrame uses InvalidateAfter(2) -> kVideoRecovery.
        rc::VideoFeedbackPayload recFb{};
        recFb.streamId = rc::kVrStreamId;
        recFb.requestKeyframe = 1;
        recFb.lastCompleteFrame = 3;
        recFb.lastGoodFrame = 2;
        recFb.queueDelayMs = 2.0f;
        recFb.fragmentsReceived = 100;
        sender.OnFeedback(recFb);
        CHECK(sender.WantsFrame() == true);
        pushFrame(false, true);  // frame 4 (recovery)
        CHECK(enc.invalidatedTimestamps.size() == 1 && enc.invalidatedTimestamps[0] == 2);

        CHECK(loop.WaitForAll(loop.sendConn->Stats().packetsSent, 4, 1500));
        {
            std::lock_guard lock(loop.mutex);
            CHECK(loop.frames.size() == 4);
            if (loop.frames.size() == 4) {
                CHECK((loop.frames[0].flags & rc::kVideoKeyframe) != 0);
                CHECK((loop.frames[3].flags & rc::kVideoRecovery) != 0);
                CHECK(loop.frames[3].bitstream.size() == encBytes);
            }
        }

        // Concurrent Send() + OnFeedback() switching FEC 5% -> 8% -> 12% -> 5%.
        std::thread fbThread([&] {
            rc::SleepMs(15);
            for (int i = 0; i < 2; i++) {
                rc::VideoFeedbackPayload fb{};
                fb.streamId = rc::kVrStreamId;
                fb.queueDelayMs = 2.0f;
                fb.fragmentsReceived = 75;
                fb.fragmentsLost = 25;
                sender.OnFeedback(fb);
            }
            rc::SleepMs(15);
            for (int i = 0; i < 2; i++) {
                rc::VideoFeedbackPayload fb{};
                fb.streamId = rc::kVrStreamId;
                fb.queueDelayMs = 2.0f;
                fb.fragmentsReceived = 50;
                fb.fragmentsLost = 50;
                sender.OnFeedback(fb);
            }
            rc::SleepMs(25);
            for (int i = 0; i < 12; i++) {
                rc::VideoFeedbackPayload fb{};
                fb.streamId = rc::kVrStreamId;
                fb.queueDelayMs = 2.0f;
                fb.fragmentsReceived = 100;
                fb.fragmentsLost = 0;
                sender.OnFeedback(fb);
                rc::SleepMs(2);
            }
        });

        constexpr int kConcFrames = 36;
        for (int i = 0; i < kConcFrames; i++) {
            pushFrame(false, false);
        }
        fbThread.join();

        const uint64_t totalSentPkts = loop.sendConn->Stats().packetsSent;
        CHECK(loop.WaitForAll(totalSentPkts, 4 + kConcFrames, 2000));
        CHECK(loop.recvConn->Stats().packetsReceived == totalSentPkts);
        CHECK(enc.bitrateUpdates.size() >= 2);
        CHECK(sender.Stats().lastFrameNs > 0);

        std::set<uint8_t> observedGroups;
        {
            std::lock_guard lock(loop.mutex);
            CHECK(loop.frames.size() == 4 + kConcFrames);
            for (uint32_t fi = 5; fi <= 4 + kConcFrames; fi++) {
                auto it = loop.wireStats.find(fi);
                CHECK(it != loop.wireStats.end());
                if (it != loop.wireStats.end()) {
                    const auto& ws = it->second;
                    CHECK(ws.fecGroups.size() == 1);
                    CHECK(ws.dataFrags == dataFragsPerFrame);
                    if (!ws.fecGroups.empty()) {
                        const uint8_t grp = *ws.fecGroups.begin();
                        observedGroups.insert(grp);
                        CHECK(ws.parityFrags == rc::VideoParityFragmentCount(dataFragsPerFrame, grp));
                    }
                }
            }
        }
        CHECK(observedGroups.count(20) == 1);  // base 5% FEC
        CHECK(observedGroups.count(8) == 1);   // escalated 12% FEC
        loop.Stop();
    }

    // (b) T-58 oversize (>2048 fragments) emits 0 datagrams and never pollutes WireCeiling with 0/enc.
    {
        SenderLoopbackPair smallLoop;
        CHECK(smallLoop.Open(256));
        smallLoop.Start();

        const size_t fragPayload = smallLoop.sendConn->MaxPayload() - maxHdr;
        rcs::VideoSender sender(smallLoop.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000,
                                /*fecPercent=*/20, /*adaptive=*/false);
        sender.SetPacingMode(3, 1'000'000);

        MockEncoder enc;
        enc.allowInvalidate = true;
        rcs::EncoderConfig ec{};
        ec.width = 1920;
        ec.height = 1080;
        ec.fps = 90.0f;
        ec.bitrateKbps = 100'000;
        CHECK(enc.Init(nullptr, ec));
        CHECK(sender.BeginFrame(enc));  // consume initial keyframe request

        const size_t normalEncBytes = 40 * fragPayload - 2 - sizeof(meta);
        rcs::EncodedFrame normalFrame{};
        normalFrame.data.assign(normalEncBytes, 0x3A);
        for (int i = 0; i < 3; i++) {
            normalFrame.keyframe = (i == 0);
            normalFrame.timestamp = uint64_t(i + 1);
            CHECK(sender.Send(normalFrame, &meta, sizeof(meta), 0, 1.0, false));
        }
        CHECK(!sender.WantsFrame());
        const uint32_t wireCapBefore = sender.TargetBitrateKbps();
        CHECK(wireCapBefore >= 50'000 && wireCapBefore < 90'000);
        const uint64_t packetsBefore = smallLoop.sendConn->Stats().packetsSent;
        const uint64_t bytesBefore = smallLoop.sendConn->Stats().bytesSent;

        // 2049 fragments > rc::kMaxFragmentsPerFrame (2048).
        const size_t oversizeEncBytes = size_t(rc::kMaxFragmentsPerFrame) * fragPayload + 1 - 2 - sizeof(meta);
        rcs::EncodedFrame oversizeFrame{};
        oversizeFrame.keyframe = true;
        oversizeFrame.timestamp = 99;
        oversizeFrame.data.assign(oversizeEncBytes, 0x7F);
        CHECK(!sender.Send(oversizeFrame, &meta, sizeof(meta), 0, 1.0, false));

        // Dropped oversize IDR must NOT emit packets, pollute WireCeiling, advance m_frameIndex,
        // or poison m_lastKeyframe/m_lastRecovery, and MUST re-arm WantsFrame().
        CHECK(smallLoop.sendConn->Stats().packetsSent == packetsBefore);
        CHECK(smallLoop.sendConn->Stats().bytesSent == bytesBefore);
        CHECK(sender.TargetBitrateKbps() == wireCapBefore);
        CHECK(sender.WantsFrame());
        sender.NotifyOversizeKeyframe();
        CHECK(sender.BeginFrame(enc));
        CHECK(enc.oversizeKeyframeCalls == 1);
        CHECK(!sender.WantsFrame());

        // Feedback reporting loss at frame 3 must NOT be suppressed as in-flight by the dropped oversize IDR.
        rc::VideoFeedbackPayload lossFb{};
        lossFb.streamId = rc::kVrStreamId;
        lossFb.requestKeyframe = 1;
        lossFb.framesLost = 1;
        lossFb.lastCompleteFrame = 3;
        lossFb.lastGoodFrame = 2;
        sender.OnFeedback(lossFb);
        CHECK(sender.WantsFrame());
        CHECK(!sender.BeginFrame(enc));  // m_lastKeyframe stayed 1 (not poisoned to 4), so frame 2 is valid for InvalidateAfter
        CHECK(sender.TakeRecovery());

        // Send one more normal frame to confirm m_frameIndex stayed contiguous (4, not 5) and WireCeiling held.
        normalFrame.keyframe = false;
        normalFrame.timestamp = 100;
        CHECK(sender.Send(normalFrame, &meta, sizeof(meta), 0, 1.0, false));
        CHECK(smallLoop.WaitForAll(smallLoop.sendConn->Stats().packetsSent, 4, 1500));
        {
            std::lock_guard lock(smallLoop.mutex);
            CHECK(smallLoop.frames.size() == 4);
            CHECK(smallLoop.frames.back().frameIndex == 4);
        }
        CHECK(sender.TargetBitrateKbps() == wireCapBefore);
        smallLoop.Stop();
    }

    // (c) OnFeedback dynamic FEC ladder (4%/10% & fallback) + adaptive=false vs adaptive=true comparison.
    {
        SenderLoopbackPair loopC;
        CHECK(loopC.Open());
        loopC.Start();
        const size_t fragPayload = loopC.sendConn->MaxPayload() - maxHdr;
        const size_t probeEncBytes = 20 * fragPayload - 2 - sizeof(meta);
        rcs::EncodedFrame probeFrame{};
        probeFrame.data.assign(probeEncBytes, 0x22);

        rcs::VideoSender fecSender(loopC.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000,
                                   /*fecPercent=*/5, /*adaptive=*/true);
        fecSender.SetPacingMode(1, 0);

        auto sendProbeDelta = [&]() -> uint64_t {
            const uint64_t before = loopC.sendConn->Stats().packetsSent;
            probeFrame.timestamp++;
            fecSender.Send(probeFrame, &meta, sizeof(meta), 0, 0.5, false);
            return loopC.sendConn->Stats().packetsSent - before;
        };

        CHECK(sendProbeDelta() == 21);  // base 5% -> group 20 -> 20 + 1

        int64_t simNow = rc::NowNs();
        auto sendLossFbAt = [&](uint32_t rxFrags, uint32_t lostFrags, int64_t dtNs = 100'000'000LL) {
            simNow += dtNs;
            rc::VideoFeedbackPayload fb{};
            fb.streamId = rc::kVrStreamId;
            fb.queueDelayMs = 2.0f;
            fb.fragmentsReceived = rxFrags;
            fb.fragmentsLost = lostFrags;
            fecSender.OnFeedback(fb, simNow);
        };

        // 6% window loss -> immediate escalation to 8% (group 12 -> 20 + 2 = 22)
        sendLossFbAt(94, 6);
        CHECK(fecSender.CurrentFecPercent() == 8);
        CHECK(sendProbeDelta() == 22);

        // 25% window loss -> immediate escalation to 12% (group 8 -> 20 + 3 = 23)
        sendLossFbAt(75, 25);
        CHECK(fecSender.CurrentFecPercent() == 12);
        CHECK(sendProbeDelta() == 23);

        // 7 clean reports (0.7 s): hold timer prevents premature collapse back to base
        for (int i = 0; i < 7; i++) sendLossFbAt(100, 0);
        CHECK(fecSender.CurrentFecPercent() == 12);
        CHECK(sendProbeDelta() == 23);

        // After 15 s hold + quiet window, steps down 12% -> 8%, then after 5 s step interval -> base 5%
        for (int i = 0; i < 160; i++) sendLossFbAt(100, 0);  // +16 s
        CHECK(fecSender.CurrentFecPercent() == 8);
        CHECK(sendProbeDelta() == 22);
        for (int i = 0; i < 60; i++) sendLossFbAt(100, 0);  // +6 s
        CHECK(fecSender.CurrentFecPercent() == 5);
        CHECK(sendProbeDelta() == 21);

        // baseFec=0%: starts with 5% startup guard, holds on micro-loss, decays to 0% after clean quiet period.
        rcs::VideoSender zeroFecSender(loopC.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000,
                                       /*fecPercent=*/0, /*adaptive=*/true);
        zeroFecSender.SetPacingMode(1, 0);
        CHECK(zeroFecSender.CurrentFecPercent() == 5);
        int64_t zeroNow = rc::NowNs();
        auto sendZeroFb = [&](uint32_t rxFrags, uint32_t lostFrags, int64_t dtNs = 100'000'000LL) {
            zeroNow += dtNs;
            rc::VideoFeedbackPayload fb{};
            fb.streamId = rc::kVrStreamId;
            fb.queueDelayMs = 2.0f;
            fb.fragmentsReceived = rxFrags;
            fb.fragmentsLost = lostFrags;
            zeroFecSender.OnFeedback(fb, zeroNow);
        };
        sendZeroFb(849, 1);  // tiny micro-loss
        CHECK(zeroFecSender.CurrentFecPercent() == 5);
        for (int i = 0; i < 200; i++) sendZeroFb(850, 0);  // 20 s clean -> decays to base 0%
        CHECK(zeroFecSender.CurrentFecPercent() == 0);

        // Dual-mode comparison: adaptive=false vs adaptive=true.
        rcs::VideoSender fixedSender(loopC.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 80'000, 5,
                                     /*adaptive=*/false);
        rcs::VideoSender adaptSender(loopC.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 80'000, 5,
                                     /*adaptive=*/true);
        fixedSender.StartAt(20'000);  // no-op for adaptive=false
        adaptSender.StartAt(20'000);
        CHECK(fixedSender.TargetBitrateKbps() == 80'000);

        int64_t fixedNow = rc::NowNs();
        rc::VideoFeedbackPayload calmFb{};
        calmFb.streamId = rc::kVrStreamId;
        calmFb.queueDelayMs = 2.0f;
        calmFb.fragmentsReceived = 100;
        fixedSender.OnFeedback(calmFb, fixedNow);
        CHECK(fixedSender.TargetBitrateKbps() == 80'000);

        fixedSender.SetMaxBitrate(95'000);
        adaptSender.SetMaxBitrate(95'000);
        CHECK(fixedSender.TargetBitrateKbps() == 95'000);  // raises ceiling directly
        CHECK(adaptSender.TargetBitrateKbps() == 95'000);  // adaptive=true also raises ceiling (congestion cap lives in m_congestionKbps)

        fixedSender.SetMaxBitrate(60'000);
        adaptSender.SetMaxBitrate(60'000);
        CHECK(fixedSender.TargetBitrateKbps() == 60'000);
        CHECK(adaptSender.TargetBitrateKbps() == 60'000);

        adaptSender.SetMaxBitrate(95'000);
        CHECK(adaptSender.TargetBitrateKbps() == 95'000);  // raising back up does not stay ratcheted at 60,000
        adaptSender.SetMaxBitrate(60'000);
        CHECK(adaptSender.TargetBitrateKbps() == 60'000);

        // adaptive=false still protects against real congestion via QueueGuard & LossBrake.
        fixedNow += 100'000'000LL;
        rc::VideoFeedbackPayload congestedFb{};
        congestedFb.streamId = rc::kVrStreamId;
        congestedFb.queueDelayMs = 200.0f;  // EMA 2*0.6 + 200*0.4 = 81.2 ms > dipAt (57 ms) -> 90% dip
        congestedFb.fragmentsReceived = 100;
        fixedSender.OnFeedback(congestedFb, fixedNow);
        CHECK(fixedSender.TargetBitrateKbps() == 54'000);  // QueueGuard 90% dip (54,000 of 60,000)

        fixedNow += 100'000'000LL;
        rc::VideoFeedbackPayload heavyLossFb{};
        heavyLossFb.streamId = rc::kVrStreamId;
        heavyLossFb.queueDelayMs = 2.0f;
        heavyLossFb.fragmentsReceived = 50;
        heavyLossFb.fragmentsLost = 50;
        fixedSender.OnFeedback(heavyLossFb, fixedNow);
        CHECK(fixedSender.TargetBitrateKbps() == 42'000);  // LossBrake heavy cut (70% of 60,000)
        loopC.Stop();
    }

    // (d) Adversarial malformed/non-finite/overflow OnFeedback inputs must not poison state.
    {
        SenderLoopbackPair loopD;
        CHECK(loopD.Open());
        loopD.Start();
        const size_t fragPayload = loopD.sendConn->MaxPayload() - maxHdr;
        rcs::EncodedFrame probeFrame{};
        probeFrame.data.assign(20 * fragPayload - 2 - sizeof(meta), 0x11);

        const float kInf = std::numeric_limits<float>::infinity();
        const float kNaN = std::numeric_limits<float>::quiet_NaN();

        // d1: Fresh sender receives +inf queueDelayMs, NaN decodeMs, -inf networkMs, negative totalLatencyMs,
        //     and uint32_t overflow fragment counts (0xFFFFFFFFu + 2u == 1u if 32-bit).
        rcs::VideoSender freshSender(loopD.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000,
                                     /*fecPercent=*/5, /*adaptive=*/true);
        freshSender.SetPacingMode(1, 0);

        rc::VideoFeedbackPayload badFb{};
        badFb.streamId = rc::kVrStreamId;
        badFb.queueDelayMs = kInf;
        badFb.decodeMs = kNaN;
        badFb.networkMs = -kInf;
        badFb.totalLatencyMs = -5.0f;
        badFb.fragmentsReceived = 0xFFFFFFFFu;
        badFb.fragmentsLost = 2u;
        freshSender.OnFeedback(badFb);

        const rcs::VideoSenderStats fs = freshSender.Stats();
        CHECK(std::isfinite(fs.queueMs) && fs.queueMs == -1.0);
        CHECK(fs.lastFeedbackNs == 0);
        CHECK(std::isfinite(fs.clientDecodeMs) && fs.clientDecodeMs == 0.0);
        CHECK(std::isfinite(fs.clientLatencyMs) && fs.clientLatencyMs == 0.0);
        CHECK(std::isfinite(fs.lossAvg) && fs.lossAvg >= 0.0 && fs.lossAvg < 0.001);
        CHECK(freshSender.TargetBitrateKbps() == 100'000);

        // d2: Warm sender with valid baseline must preserve EMA and recover cleanly after +inf / NaN / -inf / overflow.
        rcs::VideoSender warmSender(loopD.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000,
                                    /*fecPercent=*/5, /*adaptive=*/true);
        warmSender.SetPacingMode(1, 0);

        int64_t warmNow = rc::NowNs();
        rc::VideoFeedbackPayload goodFb{};
        goodFb.streamId = rc::kVrStreamId;
        goodFb.queueDelayMs = 4.0f;
        goodFb.decodeMs = 5.0f;
        goodFb.networkMs = 1.0f;
        goodFb.totalLatencyMs = 18.0f;
        goodFb.fragmentsReceived = 100;
        warmSender.OnFeedback(goodFb, warmNow);
        CHECK(std::fabs(warmSender.Stats().queueMs - 4.0) < 1e-6);
        CHECK(warmSender.TargetBitrateKbps() == 100'000);

        rc::VideoFeedbackPayload infFb = badFb;
        infFb.decodeMs = kInf;
        infFb.totalLatencyMs = kNaN;
        warmSender.OnFeedback(infFb, warmNow + 10'000'000LL);
        {
            const auto ws = warmSender.Stats();
            CHECK(std::isfinite(ws.queueMs) && std::fabs(ws.queueMs - 4.0) < 1e-6);
            CHECK(std::isfinite(ws.clientDecodeMs) && ws.clientDecodeMs == 0.0);
            CHECK(std::isfinite(ws.clientLatencyMs) && ws.clientLatencyMs == 0.0);
            CHECK(std::isfinite(ws.lossAvg) && ws.lossAvg >= 0.0 && ws.lossAvg < 0.001);
            CHECK(warmSender.TargetBitrateKbps() == 100'000);
        }

        rc::VideoFeedbackPayload nanQueueFb = goodFb;
        nanQueueFb.queueDelayMs = kNaN;
        warmSender.OnFeedback(nanQueueFb, warmNow + 20'000'000LL);
        nanQueueFb.queueDelayMs = -kInf;
        warmSender.OnFeedback(nanQueueFb, warmNow + 30'000'000LL);
        CHECK(std::fabs(warmSender.Stats().queueMs - 4.0) < 1e-6);
        CHECK(warmSender.TargetBitrateKbps() == 100'000);

        // Subsequent valid report must advance queueMs EMA normally (4.0 * 0.6 + 2.0 * 0.4 = 3.2) and keep FEC 5%.
        warmNow += 100'000'000LL;
        rc::VideoFeedbackPayload recoverFb{};
        recoverFb.streamId = rc::kVrStreamId;
        recoverFb.queueDelayMs = 2.0f;
        recoverFb.decodeMs = 6.0f;
        recoverFb.networkMs = 1.5f;
        recoverFb.totalLatencyMs = 20.0f;
        recoverFb.fragmentsReceived = 100;
        warmSender.OnFeedback(recoverFb, warmNow);
        {
            const auto ws = warmSender.Stats();
            CHECK(std::isfinite(ws.queueMs) && std::fabs(ws.queueMs - 3.2) < 1e-5);
            CHECK(std::fabs(ws.clientDecodeMs - 6.0) < 1e-5);
            CHECK(std::fabs(ws.clientLatencyMs - 20.0) < 1e-5);
            CHECK(warmSender.TargetBitrateKbps() == 100'000);
        }

        const uint64_t pktsBeforeProbe = loopD.sendConn->Stats().packetsSent;
        probeFrame.timestamp = 1;
        warmSender.Send(probeFrame, &meta, sizeof(meta), 0, 0.5, false);
        CHECK((loopD.sendConn->Stats().packetsSent - pktsBeforeProbe) == 21);  // still base 5% FEC, not 12%
        loopD.Stop();
    }

    // (e) SendFailureKind classification and live VideoSender::Send() failure attribution.
    {
        CHECK(rcs::ClassifySendFailure(/*stopping=*/true, 0, 0, 0) == rcs::SendFailureKind::Stopping);
        CHECK(rcs::ClassifySendFailure(/*stopping=*/true, 0, 0, 3) == rcs::SendFailureKind::Stopping);
        CHECK(rcs::ClassifySendFailure(/*stopping=*/false, 5, 0, 0) == rcs::SendFailureKind::None);
        CHECK(rcs::ClassifySendFailure(/*stopping=*/false, 0, 2, 3) == rcs::SendFailureKind::SocketRefused);
        CHECK(rcs::ClassifySendFailure(/*stopping=*/false, 0, 2, 2) == rcs::SendFailureKind::OversizeOrInvalid);

        // Live loopback: None -> OversizeOrInvalid (arms WantsFrame) -> None -> Stopping.
        SenderLoopbackPair failLoop;
        CHECK(failLoop.Open(256));
        failLoop.Start();
        const size_t fragPayload = failLoop.sendConn->MaxPayload() - maxHdr;
        rcs::VideoSender sender(failLoop.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000,
                                /*fecPercent=*/0, /*adaptive=*/false);
        sender.SetPacingMode(1, 0);
        CHECK(sender.LastSendFailure() == rcs::SendFailureKind::None);

        MockEncoder enc;
        rcs::EncoderConfig ec{};
        ec.width = 1920;
        ec.height = 1080;
        ec.fps = 90.0f;
        ec.bitrateKbps = 100'000;
        CHECK(enc.Init(nullptr, ec));
        CHECK(sender.BeginFrame(enc));  // consume initial keyframe request
        CHECK(!sender.WantsFrame());

        rcs::EncodedFrame smallFrame{};
        smallFrame.keyframe = true;
        smallFrame.timestamp = 1;
        smallFrame.data.assign(4 * fragPayload, 0x11);
        CHECK(sender.Send(smallFrame, &meta, sizeof(meta), 0, 1.0, false));
        CHECK(sender.LastSendFailure() == rcs::SendFailureKind::None);

        const size_t oversizeEncBytes = size_t(rc::kMaxFragmentsPerFrame) * fragPayload + 1 - 2 - sizeof(meta);
        rcs::EncodedFrame oversizeFrame{};
        oversizeFrame.keyframe = true;
        oversizeFrame.timestamp = 2;
        oversizeFrame.data.assign(oversizeEncBytes, 0x22);
        CHECK(!sender.Send(oversizeFrame, &meta, sizeof(meta), 0, 1.0, false));
        CHECK(sender.LastSendFailure() == rcs::SendFailureKind::OversizeOrInvalid);
        CHECK(sender.WantsFrame());
        CHECK(sender.BeginFrame(enc));  // consume re-armed keyframe request
        CHECK(!sender.WantsFrame());

        smallFrame.keyframe = false;
        smallFrame.timestamp = 3;
        CHECK(sender.Send(smallFrame, &meta, sizeof(meta), 0, 1.0, false));
        CHECK(sender.LastSendFailure() == rcs::SendFailureKind::None);

        sender.RequestStop();
        smallFrame.timestamp = 4;
        CHECK(!sender.Send(smallFrame, &meta, sizeof(meta), 0, 1.0, false));
        CHECK(sender.LastSendFailure() == rcs::SendFailureKind::Stopping);
        failLoop.Stop();

        // Unopened UDP socket deterministically refuses datagrams: SocketRefused must NOT arm WantsFrame().
        rc::UdpSocket refusedTx;
        auto cKey = rc::crypto::KeyPair::Generate();
        auto sKey = rc::crypto::KeyPair::Generate();
        auto sk = rc::crypto::DeriveSessionKeys(sKey.secretKey, cKey.publicKey, cKey.publicKey,
                                                sKey.publicKey, "r1-refused");
        rc::Connection refusedConn(&refusedTx, rc::NetAddress{0x7F000001, 12345}, 78, sk, true,
                                   rc::kMaxDatagramLan);
        rcs::VideoSender refusedSender(&refusedConn, rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000,
                                       /*fecPercent=*/0, /*adaptive=*/false);
        refusedSender.SetPacingMode(1, 0);
        CHECK(refusedSender.BeginFrame(enc));  // consume initial keyframe request
        CHECK(!refusedSender.WantsFrame());
        rcs::EncodedFrame refusedFrame{};
        refusedFrame.keyframe = true;
        refusedFrame.timestamp = 5;
        refusedFrame.data.assign(256, 0x33);
        CHECK(!refusedSender.Send(refusedFrame, &meta, sizeof(meta), 0, 1.0, false));
        CHECK(refusedSender.LastSendFailure() == rcs::SendFailureKind::SocketRefused);
        CHECK(!refusedSender.WantsFrame());
    }

    // (f) P3 OnFeedback time-normalization (StepQueueBaselineMs, UpdateQueueEmaMs, UpdateLossAvg)
    //     and P7 phase-1 VideoSenderStats::StageLatencyMs read-only export.
    {
        // StepQueueBaselineMs: 10 x 100 ms == 200 x 5 ms == +0.10 ms (old fixed +0.01/tick hit +2.0 ms).
        double base100 = 5.0;
        for (int i = 0; i < 10; ++i) base100 = rcs::StepQueueBaselineMs(base100, 20.0, 0.1);
        double base5 = 5.0;
        for (int i = 0; i < 200; ++i) base5 = rcs::StepQueueBaselineMs(base5, 20.0, 0.005);
        CHECK(std::fabs(base100 - 5.10) < 1e-9);
        CHECK(std::fabs(base5 - 5.10) < 1e-9);
        CHECK(std::fabs(base100 - base5) < 1e-9);
        // Instant downward tracking and initial seed when prev < 0.
        CHECK(std::fabs(rcs::StepQueueBaselineMs(5.10, 3.25, 0.005) - 3.25) < 1e-9);
        CHECK(std::fabs(rcs::StepQueueBaselineMs(-1.0, 8.5, 0.005) - 8.5) < 1e-9);
        CHECK(std::fabs(rcs::StepQueueBaselineMs(5.0, std::numeric_limits<double>::quiet_NaN(), 0.1) - 5.0) < 1e-9);
        // Reverse/zero dt must not decrement baseline.
        CHECK(std::fabs(rcs::FeedbackDtSec(0, 1'000'000'000LL) - 0.1) < 1e-9);
        CHECK(std::fabs(rcs::FeedbackDtSec(2'000'000'000LL, 1'000'000'000LL) - 0.0) < 1e-9);
        CHECK(std::fabs(rcs::StepQueueBaselineMs(5.0, 20.0, -0.5) - 5.0) < 1e-9);
        // Upward step must not overshoot queueMs when gap < 0.1 * dt.
        CHECK(std::fabs(rcs::StepQueueBaselineMs(5.0, 5.004, 0.1) - 5.004) < 1e-9);

        // UpdateQueueEmaMs: 100 ms matches legacy 0.6/0.4; 20 x 5 ms matches 1 x 100 ms.
        const double q100 = rcs::UpdateQueueEmaMs(10.0, 20.0, 0.1);
        CHECK(std::fabs(q100 - 14.0) < 1e-12);
        double q5 = 10.0;
        for (int i = 0; i < 20; ++i) q5 = rcs::UpdateQueueEmaMs(q5, 20.0, 0.005);
        CHECK(std::fabs(q5 - q100) < 1e-12);

        // UpdateLossAvg (P3-1): an empty window with dt == 0 freezes lossAvg (short urgent
        // bursts pass 0); dt > 0 is incremental idle time past the hold and decays slowly.
        double lossEmpty = 0.08;
        for (int i = 0; i < 20; ++i) lossEmpty = rcs::UpdateLossAvg(lossEmpty, 0, 0, 0, 0.0);
        CHECK(std::fabs(lossEmpty - 0.08) < 1e-12);
        const double lossIdleStep = rcs::UpdateLossAvg(0.08, 0, 0, 0, 0.1);
        const double expectIdle = 0.08 * (1.0 - (1.0 - std::exp(-0.1 / rcs::kLossIdleTauSec)));
        CHECK(std::fabs(lossIdleStep - expectIdle) < 1e-12);
        CHECK(lossIdleStep < 0.08 && lossIdleStep > 0.078);  // slow decay (tau 5 s)
        double lossIdle5s = 0.08;
        for (int i = 0; i < 50; ++i) lossIdle5s = rcs::UpdateLossAvg(lossIdle5s, 0, 0, 0, 0.1);
        CHECK(lossIdle5s > 0.028 && lossIdle5s < 0.031);  // ~0.08 * exp(-5/5) = 0.0294

        // AdvanceLossClock (P3-1): short empty windows return dt 0; idle past the 0.5 s hold
        // hands over incremental idle time; a non-empty sample resets the idle state.
        rcs::LossClockState lc{};
        CHECK(std::fabs(rcs::AdvanceLossClock(lc, true, 1'000'000'000LL) - 0.1) < 1e-12);  // first sample legacy 0.1 s
        CHECK(std::fabs(rcs::AdvanceLossClock(lc, true, 1'100'000'000LL) - 0.1) < 1e-12);
        CHECK(rcs::AdvanceLossClock(lc, true, 1'050'000'000LL) == 0.0);  // reverse timestamp never steps back
        // Empty windows at 5 ms cadence for 100 ms stay frozen (dt 0) ...
        int64_t clockNs = 1'100'000'000LL;
        const int64_t firstEmptyNs = clockNs + 5'000'000LL;
        for (int i = 0; i < 20; ++i) {
            clockNs += 5'000'000LL;
            CHECK(rcs::AdvanceLossClock(lc, false, clockNs) == 0.0);
        }
        // ... and for the rest of the 0.5 s hold (first empty at 1.105 s).
        CHECK(rcs::AdvanceLossClock(lc, false, firstEmptyNs + 490'000'000LL) == 0.0);
        const int64_t holdEndNs = firstEmptyNs + 500'000'000LL;
        CHECK(rcs::AdvanceLossClock(lc, false, holdEndNs) == 0.0);  // boundary: decay starts after
        CHECK(std::fabs(rcs::AdvanceLossClock(lc, false, holdEndNs + 100'000'000LL) - 0.1) < 1e-12);
        CHECK(std::fabs(rcs::AdvanceLossClock(lc, false, holdEndNs + 200'000'000LL) - 0.1) < 1e-12);
        CHECK(std::fabs(rcs::AdvanceLossClock(lc, false, holdEndNs + 5'200'000'000LL) - 1.0) < 1e-12);  // clamp 1 s
        CHECK(std::fabs(rcs::AdvanceLossClock(lc, true, 20'000'000'000LL) - 1.0) < 1e-12);  // real sample afterwards
        CHECK(rcs::AdvanceLossClock(lc, false, 20'050'000'000LL) == 0.0);  // fresh idle episode freezes again
        // At 100 ms, UpdateLossAvg matches legacy 0.8*prev + 0.2*lossRate within < 1e-12.
        const double loss100 = rcs::UpdateLossAvg(0.08, 100, 20, 0, 0.1);
        CHECK(std::fabs(loss100 - (0.08 * 0.8 + 0.20 * 0.2)) < 1e-12);
        // total==0 with framesLost>0 treats lossRate as 0 without NaN.
        const double lossZeroFrags = rcs::UpdateLossAvg(0.10, 0, 0, 1, 0.1);
        CHECK(std::isfinite(lossZeroFrags) && std::fabs(lossZeroFrags - 0.08) < 1e-12);

        // End-to-end VideoSender::OnFeedback playback: 20 x 5 ms empty urgent feedbacks must
        // not decay lossAvg or inflate queueBaselineMs abnormally.
        SenderLoopbackPair normLoop;
        CHECK(normLoop.Open());
        normLoop.Start();
        rcs::VideoSender normSender(normLoop.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000,
                                    /*fecPercent=*/5, /*adaptive=*/true);
        normSender.SetPacingMode(1, 0);
        int64_t tNs = 10'000'000'000LL;
        rc::VideoFeedbackPayload seedFb{};
        seedFb.streamId = rc::kVrStreamId;
        seedFb.queueDelayMs = 4.0f;
        seedFb.fragmentsReceived = 60;
        seedFb.fragmentsLost = 40;  // lossRate = 0.40 -> lossAvg = 0.08 on first 100 ms step
        normSender.OnFeedback(seedFb, tNs);
        const double seededLoss = normSender.Stats().lossAvg;
        CHECK(std::fabs(seededLoss - 0.08) < 1e-9);
        // 20 urgent empty feedbacks spaced 5 ms apart (100 ms total) with elevated queueDelayMs.
        for (int i = 0; i < 20; ++i) {
            tNs += 5'000'000LL;
            rc::VideoFeedbackPayload urgentFb{};
            urgentFb.streamId = rc::kVrStreamId;
            urgentFb.queueDelayMs = 14.0f;
            urgentFb.fragmentsReceived = 0;
            urgentFb.fragmentsLost = 0;
            urgentFb.framesLost = 0;
            normSender.OnFeedback(urgentFb, tNs);
        }
        const rcs::VideoSenderStats afterUrgent = normSender.Stats();
        // lossAvg must remain untouched (0.08), not decayed to ~0.0009.
        CHECK(std::fabs(afterUrgent.lossAvg - seededLoss) < 1e-9);
        // queueMs after 20 x 5 ms == 100 ms at 14 ms from 4 ms must match 4*0.6 + 14*0.4 = 8.0 ms.
        CHECK(std::fabs(afterUrgent.queueMs - 8.0) < 1e-6);

        // P3-1: static desktop (empty feedback every 100 ms) must not hold a stale loss
        // reading, LossBrake cut or heavy-loss state forever: the first 0.5 s freeze, then
        // lossAvg decays slowly, never causes an extra cut, and the brake releases.
        {
            SenderLoopbackPair idleLoop;
            CHECK(idleLoop.Open());
            idleLoop.Start();
            rcs::VideoSender idleSender(idleLoop.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000,
                                        /*fecPercent=*/5, /*adaptive=*/true);
            idleSender.SetPacingMode(1, 0);
            int64_t idleNs = 10'000'000'000LL;
            rc::VideoFeedbackPayload lossFb{};
            lossFb.streamId = rc::kVrStreamId;
            lossFb.queueDelayMs = 4.0f;
            lossFb.fragmentsReceived = 60;
            lossFb.fragmentsLost = 40;  // lossAvg = 0.08 -> LossBrake cuts to 70,000
            idleSender.OnFeedback(lossFb, idleNs);
            CHECK(std::fabs(idleSender.Stats().lossAvg - 0.08) < 1e-9);
            CHECK(idleSender.TargetBitrateKbps() == 70'000);
            uint32_t minTarget = idleSender.TargetBitrateKbps();
            double lossAt1s = 0.0;
            bool earlyFrozen = true;
            for (int i = 1; i <= 900; ++i) {  // 90 s of idle desktop
                idleNs += 100'000'000LL;
                rc::VideoFeedbackPayload emptyFb{};
                emptyFb.streamId = rc::kVrStreamId;
                emptyFb.queueDelayMs = -1.0f;
                idleSender.OnFeedback(emptyFb, idleNs);
                if (i <= 5) earlyFrozen = earlyFrozen && std::fabs(idleSender.Stats().lossAvg - 0.08) < 1e-9;
                if (i == 10) lossAt1s = idleSender.Stats().lossAvg;
                minTarget = std::min(minTarget, idleSender.TargetBitrateKbps());
            }
            CHECK(earlyFrozen);                            // first 0.5 s of idle: freeze
            CHECK(lossAt1s > 0.07 && lossAt1s < 0.08);     // 1 s idle: only slightly decayed
            CHECK(minTarget >= 70'000);                    // idle decay never triggers an extra LossBrake cut
            CHECK(idleSender.Stats().lossAvg < 0.003);
            CHECK(idleSender.TargetBitrateKbps() == 100'000);  // brake released after idle decay
            idleLoop.Stop();
        }

        // P7 stage latency read-only stats round-trip.
        rcs::VideoSenderStats::StageLatencyMs st{};
        st.captureLockMaxMs = 1.2;
        st.convertMaxMs = 0.8;
        st.encodeP50 = 3.1;
        st.encodeP95 = 5.4;
        st.encodeP99 = 6.9;
        st.sendWaitP99 = 2.3;
        st.lastBoundaryDebtMs = 4.5;
        st.captureLockP99 = 1.1;
        st.convertP99 = 0.7;
        st.boundaryDebtP99 = 4.2;
        normSender.SetStageLatency(st);
        const rcs::VideoSenderStats stageOut = normSender.Stats();
        CHECK(std::fabs(stageOut.stageLatency.captureLockMaxMs - 1.2) < 1e-9);
        CHECK(std::fabs(stageOut.stageLatency.convertMaxMs - 0.8) < 1e-9);
        CHECK(std::fabs(stageOut.stageLatency.encodeP50 - 3.1) < 1e-9);
        CHECK(std::fabs(stageOut.stageLatency.encodeP95 - 5.4) < 1e-9);
        CHECK(std::fabs(stageOut.stageLatency.encodeP99 - 6.9) < 1e-9);
        CHECK(std::fabs(stageOut.stageLatency.sendWaitP99 - 2.3) < 1e-9);
        CHECK(std::fabs(stageOut.stageLatency.lastBoundaryDebtMs - 4.5) < 1e-9);
        CHECK(std::fabs(stageOut.stageLatency.captureLockP99 - 1.1) < 1e-9);
        CHECK(std::fabs(stageOut.stageLatency.convertP99 - 0.7) < 1e-9);
        CHECK(std::fabs(stageOut.stageLatency.boundaryDebtP99 - 4.2) < 1e-9);
        normLoop.Stop();
    }

    // (g) P5 adaptive ceiling-probe state machine & LossBrake / SetMaxBitrate coupling.
    {
        // Pure state-transition truth table: NextAdaptiveCeilingFound & ApplyAdaptiveCeilingRiseConfig.
        using Act = rc::QueueGuard::Action;
        rc::QueueGuardConfig probeCfg{};
        rcs::ApplyAdaptiveCeilingRiseConfig(probeCfg, false);
        CHECK(probeCfg.ceilingRiseNs == 5'000'000'000LL && probeCfg.ceilingRisePercent == 10);
        rcs::ApplyAdaptiveCeilingRiseConfig(probeCfg, true);
        CHECK(probeCfg.ceilingRiseNs == 30'000'000'000LL && probeCfg.ceilingRisePercent == 5);

        CHECK(!rcs::NextAdaptiveCeilingFound(false, Act::None, false, false, false));
        CHECK(rcs::NextAdaptiveCeilingFound(false, Act::Dip, true, false, false));
        CHECK(rcs::NextAdaptiveCeilingFound(false, Act::None, false, true, false));    // shallow-queue LossBrake cut
        CHECK(rcs::NextAdaptiveCeilingFound(true, Act::None, false, true, false));     // stay slow while brake holds
        CHECK(!rcs::NextAdaptiveCeilingFound(true, Act::None, false, false, true));    // symmetric brake release (guard inactive)
        CHECK(rcs::NextAdaptiveCeilingFound(true, Act::None, true, false, true));      // guard still capping blocks brake release reset
        CHECK(rcs::NextAdaptiveCeilingFound(true, Act::Climb, true, false, true));     // guard still climbing blocks brake release reset
        CHECK(!rcs::NextAdaptiveCeilingFound(true, Act::Released, false, false, false));  // symmetric guard release (brake inactive)
        CHECK(rcs::NextAdaptiveCeilingFound(true, Act::Released, false, true, false));    // brake still active wins over guard release
        CHECK(rcs::NextAdaptiveCeilingFound(true, Act::Dip, true, false, true));          // simultaneous dip wins over brake release
        CHECK(rcs::NextAdaptiveCeilingFound(true, Act::None, true, false, false));        // hold slow while guard still capped
        CHECK(!rcs::NextAdaptiveCeilingFound(false, Act::Climb, true, false, false));     // keep fast-probe after SetMaxBitrate raise

        // End-to-end VideoSender::OnFeedback + SetMaxBitrate deterministic playback.
        SenderLoopbackPair p5Loop;
        CHECK(p5Loop.Open());
        p5Loop.Start();

        int64_t tNs = rc::NowNs() + 1'000'000'000LL;
        auto sendClean = [&](rcs::VideoSender& s, int count) {
            for (int i = 0; i < count; ++i) {
                tNs += 100'000'000LL;
                rc::VideoFeedbackPayload fb{};
                fb.streamId = rc::kVrStreamId;
                fb.queueDelayMs = 2.0f;
                fb.fragmentsReceived = 100;
                s.OnFeedback(fb, tNs);
            }
        };

        // g1a: StartAt only seeds QueueGuard ceiling (does not cap TargetBitrateKbps); shallow-queue
        //      LossBrake cut holds for 15 s at 70%, climbs at +2%/s, and releases back to 100%.
        rcs::VideoSender brakeSender(p5Loop.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000,
                                     /*fecPercent=*/5, /*adaptive=*/true);
        brakeSender.SetPacingMode(1, 0);
        brakeSender.StartAt(50'000);
        CHECK(brakeSender.TargetBitrateKbps() == 100'000);
        {
            rc::VideoFeedbackPayload lossFb{};
            lossFb.streamId = rc::kVrStreamId;
            lossFb.queueDelayMs = 2.0f;
            lossFb.fragmentsReceived = 50;
            lossFb.fragmentsLost = 50;  // lossAvg = 0.10 -> LossBrake cuts to 70,000; QueueGuard has m_cap == 0
            brakeSender.OnFeedback(lossFb, tNs);
        }
        CHECK(brakeSender.TargetBitrateKbps() == 70'000);
        // 6 s clean while inside LossBrake's 15 s hold -> stays at 70,000.
        sendClean(brakeSender, 60);
        CHECK(brakeSender.TargetBitrateKbps() == 70'000);
        // 14 s more (20 s total): past 15 s hold, LossBrake is actively climbing (+2%/s).
        sendClean(brakeSender, 140);
        const uint32_t midBrakeClimb = brakeSender.TargetBitrateKbps();
        CHECK(midBrakeClimb > 70'000 && midBrakeClimb < 100'000);
        // 12 s more (32 s total): LossBrake finishes climbing and releases back to 100,000.
        sendClean(brakeSender, 120);
        CHECK(brakeSender.TargetBitrateKbps() == 100'000);

        // g1b: LossBrake actively capping re-engages slow-probe (30 s / 5%) even without a new
        //      QueueGuard::Dip, and releasing LossBrake while QueueGuard is still capping must NOT
        //      prematurely restore fast-probe (5 s / 10%).
        rcs::VideoSender dualSender(p5Loop.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000,
                                    /*fecPercent=*/5, /*adaptive=*/true);
        dualSender.SetPacingMode(1, 0);
        tNs += 1'000'000'000LL;
        sendClean(dualSender, 1);
        {
            tNs += 100'000'000LL;
            rc::VideoFeedbackPayload dipFb{};
            dipFb.streamId = rc::kVrStreamId;
            dipFb.queueDelayMs = 200.0f;  // triggers QueueGuard::Dip -> 90,000 (m_ceiling = 100,000)
            dipFb.fragmentsReceived = 100;
            dualSender.OnFeedback(dipFb, tNs);
        }
        CHECK(dualSender.TargetBitrateKbps() == 90'000);
        // Recover from 90,000 to QueueGuard's held aim (97% of 100,000 = 97,000).
        sendClean(dualSender, 30);
        CHECK(dualSender.TargetBitrateKbps() == 97'000);
        // Raise max bitrate to unlock fast-probe (5 s / 10%), then immediately trigger a light
        // LossBrake cut (85% of 120,000 = 102,000 > 97,000, 8 s hold): LossBrake must re-engage
        // slow-probe (30 s / 5%) so QueueGuard does NOT rise after 6 s (> 5 s fast-probe).
        dualSender.SetMaxBitrate(120'000);
        {
            tNs += 100'000'000LL;
            rc::VideoFeedbackPayload lightLossFb{};
            lightLossFb.streamId = rc::kVrStreamId;
            lightLossFb.queueDelayMs = 2.0f;
            lightLossFb.fragmentsReceived = 90;
            lightLossFb.fragmentsLost = 10;  // lossAvg = 0.02 -> LossBrake cap 102,000 (8 s hold)
            dualSender.OnFeedback(lightLossFb, tNs);
        }
        CHECK(dualSender.TargetBitrateKbps() == 97'000);
        sendClean(dualSender, 60);  // t_dip + 9.1 s (> 5 s fast-probe, < 30 s slow-probe)
        CHECK(dualSender.TargetBitrateKbps() == 97'000);
        // 16 s more (t_dip + 25.1 s): LossBrake released at t_loss + 16 s (6 s ago), while QueueGuard
        // is still capping -> slow-probe must remain active until 30 s since dip.
        sendClean(dualSender, 160);
        CHECK(dualSender.TargetBitrateKbps() == 97'000);
        // 7 s more (t_dip + 32.1 s > 30 s): QueueGuard executes one +5% slow ceiling step
        // (100,000 -> 105,000, AimKbps = 101,850).
        sendClean(dualSender, 70);
        CHECK(dualSender.TargetBitrateKbps() == 101'850);

        // g2: Raising SetMaxBitrate (kbps > oldMax) immediately unlocks slow-probe; same/lower keeps it.
        rcs::VideoSender raiseSender(p5Loop.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000,
                                     /*fecPercent=*/5, /*adaptive=*/true);
        raiseSender.SetPacingMode(1, 0);
        tNs += 1'000'000'000LL;
        sendClean(raiseSender, 1);
        {
            tNs += 100'000'000LL;
            rc::VideoFeedbackPayload dipFb{};
            dipFb.streamId = rc::kVrStreamId;
            dipFb.queueDelayMs = 200.0f;  // triggers QueueGuard::Dip -> 90,000 and slow-probe (30 s / 5%)
            dipFb.fragmentsReceived = 100;
            raiseSender.OnFeedback(dipFb, tNs);
        }
        const uint32_t dippedCap = raiseSender.TargetBitrateKbps();
        CHECK(dippedCap == 90'000);
        // Let QueueGuard finish post-dip recovery up to AimKbps (97% of 100,000 = 97,000).
        sendClean(raiseSender, 30);
        const uint32_t heldCap = raiseSender.TargetBitrateKbps();
        CHECK(heldCap == 97'000);
        // Same ceiling does not unlock slow-probe: 6 s clean (t_dip + 9 s > 5 s) must stay at heldCap.
        raiseSender.SetMaxBitrate(100'000);
        sendClean(raiseSender, 60);
        CHECK(raiseSender.TargetBitrateKbps() == heldCap);
        // Lowering max bitrate also keeps slow-probe: 6 s more (t_dip + 15 s < 30 s) still holds at heldCap.
        raiseSender.SetMaxBitrate(99'000);
        sendClean(raiseSender, 60);
        CHECK(raiseSender.TargetBitrateKbps() == heldCap);
        // Raising max bitrate above oldMax immediately restores fast-probe (5 s / 10%):
        // within 3 s (t_dip + 18 s, still < 30 s), ceiling rises 100,000 -> 110,000 (AimKbps = 106,700).
        raiseSender.SetMaxBitrate(120'000);
        sendClean(raiseSender, 30);
        CHECK(raiseSender.TargetBitrateKbps() == 106'700);

        p5Loop.Stop();
    }

    std::printf("streamer VideoSender (burst WireCeiling, T-58 oversize, FEC ladder, dual-mode, adversarial feedback): ok\n");
}

static vr::HmdMatrix34_t MakeMatrixFromSnapshot(const rcvr::TrackingSnapshot& t) {
    const double qx = t.hmd.orientation[0];
    const double qy = t.hmd.orientation[1];
    const double qz = t.hmd.orientation[2];
    const double qw = t.hmd.orientation[3];
    const double pos[3] = {t.hmd.position[0], t.hmd.position[1], t.hmd.position[2]};

    vr::HmdMatrix34_t m{};
    m.m[0][0] = float(1.0 - 2.0 * (qy * qy + qz * qz));
    m.m[0][1] = float(2.0 * (qx * qy - qz * qw));
    m.m[0][2] = float(2.0 * (qx * qz + qy * qw));
    m.m[0][3] = float(pos[0]);

    m.m[1][0] = float(2.0 * (qx * qy + qz * qw));
    m.m[1][1] = float(1.0 - 2.0 * (qx * qx + qz * qz));
    m.m[1][2] = float(2.0 * (qy * qz - qx * qw));
    m.m[1][3] = float(pos[1]);

    m.m[2][0] = float(2.0 * (qx * qz - qy * qw));
    m.m[2][1] = float(2.0 * (qy * qz + qx * qw));
    m.m[2][2] = float(1.0 - 2.0 * (qx * qx + qy * qy));
    m.m[2][3] = float(pos[2]);

    return m;
}

static rcvr::TrackingSnapshot MakeSnapshot(uint64_t seq, float yawRad, float pitchRad = 0.0f, float px = 0.0f, float py = 0.0f, float pz = 0.0f) {
    rcvr::TrackingSnapshot s{};
    s.sequence = seq;
    s.hmd.position[0] = px;
    s.hmd.position[1] = py;
    s.hmd.position[2] = pz;

    const float cy = std::cos(yawRad * 0.5f);
    const float sy = std::sin(yawRad * 0.5f);
    const float cp = std::cos(pitchRad * 0.5f);
    const float sp = std::sin(pitchRad * 0.5f);

    s.hmd.orientation[0] = sp * cy;
    s.hmd.orientation[1] = cp * sy;
    s.hmd.orientation[2] = -sp * sy;
    s.hmd.orientation[3] = cp * cy;
    return s;
}

void TestLayerReprojection() {
    // 1. 单层直通测试：layers.size() == 1 时，targetIdx == 0，ComputeLayerReproj 返回 false 且矩阵为单位阵。
    {
        rcvr::TrackingSnapshot s = MakeSnapshot(100, 0.05f, 0.02f, 0.1f, 0.2f, 0.3f);
        std::deque<rcvr::TrackingSnapshot> history = {s};
        vr::HmdMatrix34_t pose0 = MakeMatrixFromSnapshot(s);
        std::vector<vr::HmdMatrix34_t> layers = {pose0};

        auto res = rcvr::SelectCompositeTargetLayer(layers, history);
        CHECK(res.targetIdx == 0);
        CHECK(res.targetTracking.sequence == 100);

        float reproj[9];
        bool needReproj = rcvr::ComputeLayerReproj(layers[0], res.targetPose, reproj);
        CHECK(!needReproj);
        CHECK(std::fabs(reproj[0] - 1.0f) < 1e-6f);
        CHECK(std::fabs(reproj[4] - 1.0f) < 1e-6f);
        CHECK(std::fabs(reproj[8] - 1.0f) < 1e-6f);
        CHECK(std::fabs(reproj[1]) < 1e-6f && std::fabs(reproj[2]) < 1e-6f && std::fabs(reproj[3]) < 1e-6f);
        CHECK(std::fabs(reproj[5]) < 1e-6f && std::fabs(reproj[6]) < 1e-6f && std::fabs(reproj[7]) < 1e-6f);
    }

    // 2. 多层选最新层测试：layers[0] 匹配 history 中旧样本 seq=10，layers[1] 匹配新样本 seq=12
    //    → 选中 targetIdx == 1；layers[1] 直通（false），layers[0] 开启重投影（true）。
    {
        rcvr::TrackingSnapshot s10 = MakeSnapshot(10, 0.02f, 0.0f, 0.0f, 0.0f, 0.0f);
        rcvr::TrackingSnapshot s12 = MakeSnapshot(12, 0.08f, 0.0f, 0.0f, 0.0f, 0.0f);
        std::deque<rcvr::TrackingSnapshot> history = {s10, s12};
        vr::HmdMatrix34_t pose0 = MakeMatrixFromSnapshot(s10);
        vr::HmdMatrix34_t pose1 = MakeMatrixFromSnapshot(s12);
        std::vector<vr::HmdMatrix34_t> layers = {pose0, pose1};

        auto res = rcvr::SelectCompositeTargetLayer(layers, history);
        CHECK(res.targetIdx == 0);
        CHECK(res.targetTracking.sequence == 10);

        float reproj0[9];
        bool needReproj0 = rcvr::ComputeLayerReproj(layers[0], res.targetPose, reproj0);
        CHECK(!needReproj0);

        float reproj1[9];
        bool needReproj1 = rcvr::ComputeLayerReproj(layers[1], res.targetPose, reproj1);
        CHECK(needReproj1);
    }

    // 3. 游戏停帧掉出历史窗口测试（P1-5 新语义）：layers[0] 姿态已不在 32 条 history 内
    //    （matched == false），基准层仍是"最小可用 originalIndex"的 Layer 0；基准层未匹配时
    //    targetTracking.sequence 必须是 0（桥协议的"无跟踪帧"哨兵值：TrackingTargetCache::Get
    //    拒绝 0 → SelectPredictedDisplay 走估计显示时间路径），严禁借用 history.back() 的 seq
    //    伪造一个跟踪帧。旧断言 == 51 正是被禁止的伪造行为。
    {
        std::deque<rcvr::TrackingSnapshot> history;
        for (uint64_t seq = 20; seq <= 51; seq++) {
            history.push_back(MakeSnapshot(seq, float(seq) * 0.001f, 0.0f, 0.0f, 0.0f, 0.0f));
        }
        CHECK(history.size() == 32);
        // 手工标注时钟字段，用于验证"未匹配时时间字段仍取最新样本、唯独 sequence 归零"。
        history.front().headsetTargetNs = 111;
        history.back().headsetTargetNs = 44445555;

        rcvr::TrackingSnapshot sOld = MakeSnapshot(5, 0.5f, 0.0f, 10.0f, 0.0f, 0.0f);
        vr::HmdMatrix34_t pose0 = MakeMatrixFromSnapshot(sOld);
        vr::HmdMatrix34_t pose1 = MakeMatrixFromSnapshot(history[30]); // seq=50

        std::vector<vr::HmdMatrix34_t> layers = {pose0, pose1};
        auto res = rcvr::SelectCompositeTargetLayer(layers, history);
        CHECK(res.targetIdx == 0);
        CHECK(res.trackingMatched == false);
        CHECK(res.targetTracking.sequence == 0);  // 不得为 51（最新历史）也不得为 5（停帧 seq）
        CHECK(res.targetTracking.headsetTargetNs == 44445555);  // 时钟参考仍取 history.back()
        CHECK(res.renderPoseValid == true);  // pose0 本身是合法刚阵，只是 *时间* 失去依据
        // renderPose 必须是游戏实际绘制用的矩阵（pose0）换算出的姿态——与借用哪条历史无关。
        for (int k = 0; k < 4; k++) {
            CHECK(std::fabs(res.renderPose.orientation[k] - sOld.hmd.orientation[k]) < 1e-6f);
        }
        for (int k = 0; k < 3; k++) {
            CHECK(std::fabs(res.renderPose.position[k] - sOld.hmd.position[k]) < 1e-6f);
        }

        std::vector<vr::HmdMatrix34_t> layersBothDropped = {pose0, pose0};
        auto resDropped = rcvr::SelectCompositeTargetLayer(layersBothDropped, history);
        CHECK(resDropped.targetIdx == 0);
        CHECK(resDropped.trackingMatched == false);
        CHECK(resDropped.targetTracking.sequence == 0);  // 同样不得伪造跟踪帧
    }

    // 3b. 同 seq 平局时覆盖层不得抢占基准层：必须选 Layer 0。
    {
        rcvr::TrackingSnapshot s20 = MakeSnapshot(20, 0.04f, 0.0f, 0.1f, 0.2f, 0.3f);
        std::deque<rcvr::TrackingSnapshot> history = {s20};
        vr::HmdMatrix34_t pose = MakeMatrixFromSnapshot(s20);
        std::vector<vr::HmdMatrix34_t> layers = {pose, pose};
        auto res = rcvr::SelectCompositeTargetLayer(layers, history);
        CHECK(res.targetIdx == 0);
        CHECK(res.trackingMatched == true);
        CHECK(res.targetTracking.sequence == 20);
    }

    // 3c. 属性测试：无论覆盖层姿态更新/更旧/相同，只要 Layer 0 姿态可用，基准始终是 Layer 0，
    //     且 targetTracking 只能是 Layer 0 自己的匹配样本（sequence == 100+i）——覆盖层的
    //     seq = 100+i+(i%3)-1 只允许影响历史窗口内容，不允许污染基准层的时序标注。
    for (int i = 1; i <= 24; i++) {
        rcvr::TrackingSnapshot base = MakeSnapshot(uint64_t(100 + i), 0.01f * float(i));
        rcvr::TrackingSnapshot overlay = MakeSnapshot(uint64_t(100 + i + (i % 3) - 1), 0.01f * float(i) + 0.02f);
        std::deque<rcvr::TrackingSnapshot> history = {base, overlay};
        std::vector<vr::HmdMatrix34_t> layers = {MakeMatrixFromSnapshot(base),
                                                 MakeMatrixFromSnapshot(overlay)};
        auto res = rcvr::SelectCompositeTargetLayer(layers, history);
        CHECK(res.targetIdx == 0);
        CHECK(res.trackingMatched == true);
        CHECK(res.targetTracking.sequence == uint64_t(100 + i));
        CHECK(res.renderPoseValid == true);
    }
    // 3d. Layer 0 姿态非有限（NaN）时不可用，回退到 Layer 1，且不产生 NaN 基准。
    {
        rcvr::TrackingSnapshot base = MakeSnapshot(200, 0.03f);
        std::deque<rcvr::TrackingSnapshot> history = {base};
        vr::HmdMatrix34_t bad{};
        bad.m[0][0] = std::numeric_limits<float>::quiet_NaN();
        std::vector<rcvr::ValidLayerEntry> validLayers = {{0, bad}, {1, MakeMatrixFromSnapshot(base)}};
        auto res = rcvr::SelectCompositeTargetLayer(validLayers, history);
        CHECK(res.targetIdx == 1);
        CHECK(res.trackingMatched == true);
        CHECK(res.targetTracking.sequence == 200);
        CHECK(res.renderPoseValid == true);
    }

    // 3e. 各类"看似正常"的坏 Layer 0 姿态（全零 / NaN / 列长度×2 非正交 / 镜像 det=-1）+ 更高
    //     索引的可用层 → 基准必须落在 *最小可用 originalIndex*（这里是 4，不是数组首位、更不是
    //     最后一个可用层 7）。同时直接钉死 IsUsableLayerPose 对四类坏矩阵的拒绝（防止"选层碰巧
    //     对了"掩盖"坏矩阵其实可用"）。
    {
        rcvr::TrackingSnapshot base = MakeSnapshot(200, 0.03f, 0.0f, 0.1f, 0.2f, 0.3f);
        std::deque<rcvr::TrackingSnapshot> history = {base};
        vr::HmdMatrix34_t good = MakeMatrixFromSnapshot(base);

        vr::HmdMatrix34_t allZero{};  // 恒零：列范数 0，det = 0 → 不可用
        vr::HmdMatrix34_t nanPose{};
        nanPose.m[1][2] = std::numeric_limits<float>::quiet_NaN();  // 非有限 → 不可用
        vr::HmdMatrix34_t scaled = good;  // 整体 ×2：列范数 4 ≠ 1 → 非正交 → 不可用
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 3; c++) scaled.m[r][c] *= 2.0f;
        vr::HmdMatrix34_t mirrored = good;  // 第一行取反：仍正交但 det = -1（镜像手性）→ 不可用
        mirrored.m[0][0] = -mirrored.m[0][0];
        mirrored.m[0][1] = -mirrored.m[0][1];
        mirrored.m[0][2] = -mirrored.m[0][2];

        const vr::HmdMatrix34_t bads[4] = {allZero, nanPose, scaled, mirrored};
        for (const auto& bad : bads) {
            CHECK(!rcvr::IsUsableLayerPose(bad));
            std::vector<rcvr::ValidLayerEntry> entries = {{9, bad}, {4, good}, {7, good}};
            auto res = rcvr::SelectCompositeTargetLayer(entries, history);
            CHECK(res.targetIdx == 4);
            CHECK(res.trackingMatched == true);
            CHECK(res.targetTracking.sequence == 200);
            CHECK(res.renderPoseValid == true);
        }
        CHECK(rcvr::IsUsableLayerPose(good));
    }

    // 3f. 全部姿态不可用 → 回退到最小 originalIndex（旧语义的"最后一个有效层"已废弃），
    //     sequence 归 0，且任何输出字段不得为 NaN：renderPoseValid == false 时 renderPose
    //     回退到 snap.hmd（history 最新样本的姿态，有限值）。
    {
        rcvr::TrackingSnapshot s201 = MakeSnapshot(201, 0.06f, 0.0f, 1.0f, 2.0f, 3.0f);
        std::deque<rcvr::TrackingSnapshot> history = {MakeSnapshot(200, 0.03f), s201};
        vr::HmdMatrix34_t zeros{};
        vr::HmdMatrix34_t nanM{};
        nanM.m[2][3] = std::numeric_limits<float>::quiet_NaN();
        vr::HmdMatrix34_t mirrorX{};  // diag(-1,1,1)：正交但 det = -1
        mirrorX.m[0][0] = -1.0f;
        mirrorX.m[1][1] = 1.0f;
        mirrorX.m[2][2] = 1.0f;
        std::vector<rcvr::ValidLayerEntry> entries = {{4, zeros}, {1, nanM}, {8, mirrorX}};
        auto res = rcvr::SelectCompositeTargetLayer(entries, history);
        CHECK(res.targetIdx == 1);  // 最小 originalIndex，不是 evaluated.back()（8）
        CHECK(res.trackingMatched == false);
        CHECK(res.targetTracking.sequence == 0);
        CHECK(res.renderPoseValid == false);  // NaN 矩阵换算必须报告失败
        for (int k = 0; k < 4; k++) {
            CHECK(std::isfinite(res.renderPose.orientation[k]));
            CHECK(std::fabs(res.renderPose.orientation[k] - s201.hmd.orientation[k]) < 1e-6f);
        }
        for (int k = 0; k < 3; k++) {
            CHECK(std::isfinite(res.renderPose.position[k]));
            CHECK(std::fabs(res.renderPose.position[k] - float(k + 1)) < 1e-6f);  // 手写期望 (1,2,3)
        }
        // 空 history + 全部不可用：同样不得崩溃/NaN，renderPose 退化为零值哨兵快照的姿态。
        std::deque<rcvr::TrackingSnapshot> emptyHistory;
        auto resEmpty = rcvr::SelectCompositeTargetLayer(entries, emptyHistory);
        CHECK(resEmpty.targetIdx == 1);
        CHECK(resEmpty.targetTracking.sequence == 0);
        CHECK(resEmpty.renderPoseValid == false);
        for (int k = 0; k < 4; k++) CHECK(std::isfinite(resEmpty.renderPose.orientation[k]));
        for (int k = 0; k < 3; k++) CHECK(std::isfinite(resEmpty.renderPose.position[k]));
    }

    // 3g. 独立手算基准用例（打破 MakeMatrixFromSnapshot ↔ MatchHistoryPose/MatrixToBridgePose
    //     的循环验证）。期望值全部来自教科书旋转公式，与本文件 helper 无关：
    //     绕 +Y 右手 yaw θ=π/2：R_y(θ) = [[cosθ,0,sinθ],[0,1,0],[-sinθ,0,cosθ]]
    //       → θ=π/2（cos、sin 取精确 0/1）得 [[0,0,1],[0,1,0],[-1,0,0]]，平移列 (0.1,0.2,0.3)。
    //     对应单位四元数 (x,y,z,w) = (0, sin(θ/2), 0, cos(θ/2)) = (0, 0.70710678, 0, 0.70710678)
    //       （sin(π/4)=cos(π/4)=√2/2=0.70710678…，手算）。
    //     代入 MatrixToBridgePose 的 Shepperd 分支独立复算：trace = 0+1+0 = 1 > 0 → w 分支，
    //       s = 2·√(trace+1) = 2√2 = 2.8284271；w = 0.25s = 0.70710678；
    //       x = (R[2][1]-R[1][2])/s = (0-0)/s = 0；
    //       y = (R[0][2]-R[2][0])/s = (1-(-1))/2.8284271 = 0.70710678；
    //       z = (R[1][0]-R[0][1])/s = (0-0)/s = 0。两条推导链独立得出同一四元数 → 期望成立。
    {
        const float kSin45 = 0.70710678f;  // sin(π/4) = cos(π/4)，手算常数
        rcvr::TrackingSnapshot s77{};
        s77.sequence = 77;
        s77.hmd.orientation[0] = 0.0f;
        s77.hmd.orientation[1] = kSin45;
        s77.hmd.orientation[2] = 0.0f;
        s77.hmd.orientation[3] = kSin45;
        s77.hmd.position[0] = 0.1f;
        s77.hmd.position[1] = 0.2f;
        s77.hmd.position[2] = 0.3f;
        std::deque<rcvr::TrackingSnapshot> history = {s77};

        vr::HmdMatrix34_t m90{};
        m90.m[0][0] = 0.0f;  m90.m[0][1] = 0.0f; m90.m[0][2] = 1.0f;  m90.m[0][3] = 0.1f;
        m90.m[1][0] = 0.0f;  m90.m[1][1] = 1.0f; m90.m[1][2] = 0.0f;  m90.m[1][3] = 0.2f;
        m90.m[2][0] = -1.0f; m90.m[2][1] = 0.0f; m90.m[2][2] = 0.0f;  m90.m[2][3] = 0.3f;

        std::vector<vr::HmdMatrix34_t> layers = {m90};
        auto res = rcvr::SelectCompositeTargetLayer(layers, history);
        CHECK(res.targetIdx == 0);
        CHECK(res.trackingMatched == true);  // 教科书矩阵 vs 教科书四元数：L1 分数远小于 0.01
        CHECK(res.targetTracking.sequence == 77);
        CHECK(res.renderPoseValid == true);
        CHECK(std::fabs(res.renderPose.orientation[0]) < 1e-6f);
        CHECK(std::fabs(res.renderPose.orientation[1] - kSin45) < 1e-6f);
        CHECK(std::fabs(res.renderPose.orientation[2]) < 1e-6f);
        CHECK(std::fabs(res.renderPose.orientation[3] - kSin45) < 1e-6f);
        CHECK(std::fabs(res.renderPose.position[0] - 0.1f) < 1e-6f);
        CHECK(std::fabs(res.renderPose.position[1] - 0.2f) < 1e-6f);
        CHECK(std::fabs(res.renderPose.position[2] - 0.3f) < 1e-6f);

        // 反向半边：单位矩阵（头文件明文"故意不拒绝"）面对只有 yaw-90 样本的 history →
        // 距离分数 ≈ 4 ≫ 0.01 → 未匹配 → sequence 必须为 0（history 再丰富也不许借 seq），
        // 而 renderPose 仍是提交的单位阵本身（期望四元数 (0,0,0,1)：trace=3 → w 分支
        // s=4，w=1，x=y=z=0 —— 亦为手算）。
        vr::HmdMatrix34_t ident{};
        ident.m[0][0] = 1.0f;
        ident.m[1][1] = 1.0f;
        ident.m[2][2] = 1.0f;
        CHECK(rcvr::IsUsableLayerPose(ident));  // OpenVR 无姿态早期的真实语义，不得判为不可用
        std::vector<vr::HmdMatrix34_t> layerIdent = {ident};
        auto resIdent = rcvr::SelectCompositeTargetLayer(layerIdent, history);
        CHECK(resIdent.targetIdx == 0);
        CHECK(resIdent.trackingMatched == false);
        CHECK(resIdent.targetTracking.sequence == 0);
        CHECK(resIdent.renderPoseValid == true);
        CHECK(std::fabs(resIdent.renderPose.orientation[0]) < 1e-6f);
        CHECK(std::fabs(resIdent.renderPose.orientation[1]) < 1e-6f);
        CHECK(std::fabs(resIdent.renderPose.orientation[2]) < 1e-6f);
        CHECK(std::fabs(resIdent.renderPose.orientation[3] - 1.0f) < 1e-6f);
        CHECK(std::fabs(resIdent.renderPose.position[0]) < 1e-6f);

        // Zero matrix must be rejected by MatrixToBridgePose instead of returning flipped (1,0,0,0).
        vr::HmdMatrix34_t zeroMat{};
        rcvr::BridgePose zeroPose{};
        CHECK(!rcvr::MatrixToBridgePose(zeroMat, zeroPose));
        std::vector<vr::HmdMatrix34_t> layerZero = {zeroMat};
        auto resZero = rcvr::SelectCompositeTargetLayer(layerZero, history);
        CHECK(resZero.targetIdx == 0);
        CHECK(resZero.renderPoseValid == false);
    }

    // 4. 旋转方向符号测试：
    //    头显向右转（绕 +Y 顺时针 -theta）：ReprojectEyeUv(0.5, 0.5, ...) 输出 outU > 0.5（采样旧帧右侧）、outV ≈ 0.5。
    //    头显向上抬（绕 +X 逆时针 +theta）：输出 outV < 0.5（采样旧帧上方）、outU ≈ 0.5。
    //    大角度转出视野边界时返回 false（触发越界填黑/透明）。
    {
        const float fovTan[4] = {1.0f, 1.0f, 1.0f, 1.0f};

        // 头显向右转
        rcvr::TrackingSnapshot sLayer = MakeSnapshot(1, 0.0f, 0.0f);
        rcvr::TrackingSnapshot sTargetRight = MakeSnapshot(2, -0.1f, 0.0f);
        vr::HmdMatrix34_t mLayer = MakeMatrixFromSnapshot(sLayer);
        vr::HmdMatrix34_t mTargetRight = MakeMatrixFromSnapshot(sTargetRight);

        float reprojRight[9];
        bool enRight = rcvr::ComputeLayerReproj(mLayer, mTargetRight, reprojRight);
        CHECK(enRight);

        float outU = 0.0f, outV = 0.0f;
        bool okRight = rcvr::ReprojectEyeUv(0.5f, 0.5f, fovTan, reprojRight, outU, outV);
        CHECK(okRight);
        CHECK(outU > 0.5f);
        CHECK(std::fabs(outV - 0.5f) < 1e-4f);

        // 头显向上抬
        rcvr::TrackingSnapshot sTargetUp = MakeSnapshot(3, 0.0f, 0.1f);
        vr::HmdMatrix34_t mTargetUp = MakeMatrixFromSnapshot(sTargetUp);

        float reprojUp[9];
        bool enUp = rcvr::ComputeLayerReproj(mLayer, mTargetUp, reprojUp);
        CHECK(enUp);

        bool okUp = rcvr::ReprojectEyeUv(0.5f, 0.5f, fovTan, reprojUp, outU, outV);
        CHECK(okUp);
        CHECK(outV < 0.5f);
        CHECK(std::fabs(outU - 0.5f) < 1e-4f);

        // 大角度转出视野边界
        rcvr::TrackingSnapshot sTargetHuge = MakeSnapshot(4, -1.2f, 0.0f);
        vr::HmdMatrix34_t mTargetHuge = MakeMatrixFromSnapshot(sTargetHuge);
        float reprojHuge[9];
        rcvr::ComputeLayerReproj(mLayer, mTargetHuge, reprojHuge);
        bool okHuge = rcvr::ReprojectEyeUv(0.5f, 0.5f, fovTan, reprojHuge, outU, outV);
        CHECK(!okHuge);
    }

    // 5. 非对称 FOV + OpenGL 翻转 bounds 测试：
    //    使用非对称 fovTan = {1.0, 1.2, 0.97, 1.43} 与 vMin=1.0, vMax=0.0，
    //    验证零旋转恒等映射及小角度旋转映射数值精确。
    {
        const float fovTan[4] = {1.0f, 1.2f, 0.97f, 1.43f};
        const float identityM[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};

        for (float u : {0.0f, 0.25f, 0.5f, 0.75f, 1.0f}) {
            for (float v : {0.0f, 0.25f, 0.5f, 0.75f, 1.0f}) {
                float outU = 0.0f, outV = 0.0f;
                bool ok = rcvr::ReprojectEyeUv(u, v, fovTan, identityM, outU, outV);
                CHECK(ok);
                CHECK(std::fabs(outU - u) < 1e-6f);
                CHECK(std::fabs(outV - v) < 1e-6f);

                float texV = (1.0f - outV);
                CHECK(std::fabs(texV - (1.0f - v)) < 1e-6f);
            }
        }

        rcvr::TrackingSnapshot sLayer = MakeSnapshot(1, 0.0f, 0.0f);
        rcvr::TrackingSnapshot sTarget = MakeSnapshot(2, -0.01f, 0.0f);
        vr::HmdMatrix34_t mLayer = MakeMatrixFromSnapshot(sLayer);
        vr::HmdMatrix34_t mTarget = MakeMatrixFromSnapshot(sTarget);
        float reproj[9];
        rcvr::ComputeLayerReproj(mLayer, mTarget, reproj);

        float outU = 0.0f, outV = 0.0f;
        bool ok = rcvr::ReprojectEyeUv(0.5f, 0.5f, fovTan, reproj, outU, outV);
        CHECK(ok);
        CHECK(outU > 0.5f && outU < 0.6f);
        CHECK(std::fabs(outV - 0.5f) < 1e-3f);
    }

    // 6. HLSL 编译门禁：用 D3DCompile 实际编译更新后的 kBlitShader（vs_5_0 和 ps_5_0），
    //    要求返回 S_OK 且无任何编译错误或导数控制流警告。
    {
        ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
        HRESULT hrVs = D3DCompile(rcvr::kBlitShader, std::strlen(rcvr::kBlitShader), "kBlitShader", nullptr, nullptr,
                                  "vs", "vs_5_0", D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0, &vsBlob, &errBlob);
        if (FAILED(hrVs) && errBlob) {
            std::printf("VS compile error: %s\n", (char*)errBlob->GetBufferPointer());
        }
        CHECK(SUCCEEDED(hrVs));
        CHECK(vsBlob != nullptr);

        errBlob.Reset();
        HRESULT hrPs = D3DCompile(rcvr::kBlitShader, std::strlen(rcvr::kBlitShader), "kBlitShader", nullptr, nullptr,
                                  "ps", "ps_5_0", D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0, &psBlob, &errBlob);
        if (FAILED(hrPs) && errBlob) {
            std::printf("PS compile error: %s\n", (char*)errBlob->GetBufferPointer());
        }
        CHECK(SUCCEEDED(hrPs));
        CHECK(psBlob != nullptr);
    }

    std::printf("layer reprojection (single passthrough, base-layer priority, unmatched -> sequence 0, "
                "unusable pose fallback, drop history, rotation signs, asymmetric fov/gl, D3DCompile): ok\n");
}

void Test10BitPipelineDitherStereoAndSrgb() {
    ComPtr<ID3D11DeviceContext> ctx;
    auto dev = CreateHardwareOrWarpDevice(ctx);
    CHECK(dev != nullptr);
    if (!dev) return;

    // 1. Foveator 10-bit (R10G10B10A2_UNORM) -> ColorConverter P010
    constexpr uint32_t eyeW = 128, eyeH = 64, fullW = eyeW * 2;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = fullW;
    td.Height = eyeH;
    td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    auto pack10 = [](uint32_t r, uint32_t g, uint32_t b, uint32_t a) -> uint32_t {
        return (a << 30) | (b << 20) | (g << 10) | r;
    };
    std::vector<uint32_t> px10(size_t(fullW) * eyeH);
    for (uint32_t y = 0; y < eyeH; y++) {
        for (uint32_t x = 0; x < fullW; x++) {
            px10[size_t(y) * fullW + x] = (x < eyeW) ? pack10(512, 512, 512, 3) : pack10(0, 1023, 0, 3);
        }
    }
    D3D11_SUBRESOURCE_DATA init10{px10.data(), fullW * 4, 0};
    ComPtr<ID3D11Texture2D> src10;
    CHECK(SUCCEEDED(dev->CreateTexture2D(&td, &init10, &src10)));

    rcs::Foveator fov10;
    const uint32_t fovEyeW = rcs::Foveator::EncodedSize(eyeW, 0.45f);
    const uint32_t fovEyeH = rcs::Foveator::EncodedSize(eyeH, 0.45f);
    CHECK(fov10.Init(dev.Get(), eyeW, eyeH, fovEyeW, fovEyeH, 0.45f, true));
    D3D11_TEXTURE2D_DESC fovDesc{};
    fov10.Output()->GetDesc(&fovDesc);
    CHECK(fovDesc.Format == DXGI_FORMAT_R10G10B10A2_UNORM);
    const float starts[2][2] = {{0.275f, 0.275f}, {0.275f, 0.275f}};
    CHECK(fov10.Squeeze(ctx.Get(), src10.Get(), starts));

    rcs::ColorConverter conv10;
    CHECK(conv10.Init(dev.Get(), fovEyeW * 2, fovEyeH, true, true));
    CHECK(conv10.Convert(ctx.Get(), fov10.Output()));
    D3D11_TEXTURE2D_DESC p010Desc{};
    conv10.Output()->GetDesc(&p010Desc);
    CHECK(p010Desc.Format == DXGI_FORMAT_P010);

    // 2. ColorConverter 8-bit + dithering + stereo UV eye-seam clamp
    rcs::ColorConverter conv8;
    CHECK(conv8.Init(dev.Get(), fullW, eyeH, false, true));
    CHECK(conv8.Convert(ctx.Get(), src10.Get()));
    D3D11_TEXTURE2D_DESC nv12Desc{};
    conv8.Output()->GetDesc(&nv12Desc);
    nv12Desc.Usage = D3D11_USAGE_STAGING;
    nv12Desc.BindFlags = 0;
    nv12Desc.MiscFlags = 0;
    nv12Desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging8;
    CHECK(SUCCEEDED(dev->CreateTexture2D(&nv12Desc, nullptr, &staging8)));
    ctx->CopyResource(staging8.Get(), conv8.Output());
    ctx->Flush();
    D3D11_MAPPED_SUBRESOURCE map8{};
    CHECK(SUCCEEDED(ctx->Map(staging8.Get(), 0, D3D11_MAP_READ, 0, &map8)));
    const uint8_t* uvRow = static_cast<const uint8_t*>(map8.pData) + size_t(eyeH + eyeH / 4) * map8.RowPitch;
    // Last chroma pair of left eye (must stay neutral gray ~128, not bled by right eye green)
    const int leftEdgeU = uvRow[(eyeW - 2)];
    const int leftEdgeV = uvRow[(eyeW - 2) + 1];
    // First chroma pair of right eye (must stay green < 60, not bled by left eye gray)
    const int rightEdgeU = uvRow[eyeW];
    const int rightEdgeV = uvRow[eyeW + 1];
    ctx->Unmap(staging8.Get(), 0);
    if (!(leftEdgeU >= 124 && leftEdgeU <= 132 && leftEdgeV >= 124 && leftEdgeV <= 132 &&
          rightEdgeU < 60 && rightEdgeV < 60)) {
        std::printf("DEBUG UV seam: left=(%d,%d) right=(%d,%d)\n", leftEdgeU, leftEdgeV, rightEdgeU, rightEdgeV);
    }
    CHECK(leftEdgeU >= 124 && leftEdgeU <= 132 && leftEdgeV >= 124 && leftEdgeV <= 132);
    CHECK(rightEdgeU < 60 && rightEdgeV < 60);

    // 3. kBlitShader on R10G10B10A2_UNORM with reproj2.w = 1.0 (LinearToSrgb)
    ComPtr<ID3DBlob> vsBlob, psBlob, errBlob;
    CHECK(SUCCEEDED(D3DCompile(rcvr::kBlitShader, std::strlen(rcvr::kBlitShader), "kBlitShader", nullptr, nullptr,
                               "vs", "vs_5_0", D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0, &vsBlob, &errBlob)));
    CHECK(SUCCEEDED(D3DCompile(rcvr::kBlitShader, std::strlen(rcvr::kBlitShader), "kBlitShader", nullptr, nullptr,
                               "ps", "ps_5_0", D3DCOMPILE_ENABLE_STRICTNESS | D3DCOMPILE_WARNINGS_ARE_ERRORS, 0, &psBlob, &errBlob)));
    ComPtr<ID3D11VertexShader> vs;
    ComPtr<ID3D11PixelShader> ps;
    CHECK(SUCCEEDED(dev->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &vs)));
    CHECK(SUCCEEDED(dev->CreatePixelShader(psBlob->GetBufferPointer(), psBlob->GetBufferSize(), nullptr, &ps)));

    D3D11_TEXTURE2D_DESC ftd{};
    ftd.Width = 4; ftd.Height = 4; ftd.MipLevels = ftd.ArraySize = 1;
    ftd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    ftd.SampleDesc.Count = 1;
    ftd.Usage = D3D11_USAGE_DEFAULT;
    ftd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    // Float16(0.2) = 0x3266
    std::vector<uint16_t> f16(4 * 4 * 4, 0x3266);
    D3D11_SUBRESOURCE_DATA fInit{f16.data(), 4 * 8, 0};
    ComPtr<ID3D11Texture2D> fSrc;
    CHECK(SUCCEEDED(dev->CreateTexture2D(&ftd, &fInit, &fSrc)));
    ComPtr<ID3D11ShaderResourceView> fSrv;
    CHECK(SUCCEEDED(dev->CreateShaderResourceView(fSrc.Get(), nullptr, &fSrv)));

    D3D11_TEXTURE2D_DESC otd{};
    otd.Width = 4; otd.Height = 4; otd.MipLevels = otd.ArraySize = 1;
    otd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    otd.SampleDesc.Count = 1;
    otd.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> oDst;
    CHECK(SUCCEEDED(dev->CreateTexture2D(&otd, nullptr, &oDst)));
    ComPtr<ID3D11RenderTargetView> oRtv;
    CHECK(SUCCEEDED(dev->CreateRenderTargetView(oDst.Get(), nullptr, &oRtv)));

    rcvr::LayerConstants lc{};
    lc.rect[2] = 1.0f; lc.rect[3] = 1.0f;
    lc.reproj0[0] = 1.0f; lc.reproj1[1] = 1.0f; lc.reproj2[2] = 1.0f; lc.reproj2[3] = 1.0f;
    D3D11_BUFFER_DESC cbd{sizeof(lc), D3D11_USAGE_IMMUTABLE, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA cInit{&lc, 0, 0};
    ComPtr<ID3D11Buffer> cb;
    CHECK(SUCCEEDED(dev->CreateBuffer(&cbd, &cInit, &cb)));
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    ComPtr<ID3D11SamplerState> samp;
    CHECK(SUCCEEDED(dev->CreateSamplerState(&sd, &samp)));

    D3D11_VIEWPORT vp{0, 0, 4, 4, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->OMSetRenderTargets(1, oRtv.GetAddressOf(), nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs.Get(), nullptr, 0);
    ctx->PSSetShader(ps.Get(), nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, cb.GetAddressOf());
    ctx->PSSetShaderResources(0, 1, fSrv.GetAddressOf());
    ctx->PSSetSamplers(0, 1, samp.GetAddressOf());
    ctx->Draw(3, 0);

    otd.Usage = D3D11_USAGE_STAGING;
    otd.BindFlags = 0;
    otd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> oStg;
    CHECK(SUCCEEDED(dev->CreateTexture2D(&otd, nullptr, &oStg)));
    ctx->CopyResource(oStg.Get(), oDst.Get());
    D3D11_MAPPED_SUBRESOURCE oMap{};
    CHECK(SUCCEEDED(ctx->Map(oStg.Get(), 0, D3D11_MAP_READ, 0, &oMap)));
    const uint32_t outPx = *static_cast<const uint32_t*>(oMap.pData);
    ctx->Unmap(oStg.Get(), 0);
    const float outR = float(outPx & 0x3FFu) / 1023.0f;
    const float expectedSrgb = 1.055f * std::pow(0.2f, 1.0f / 2.4f) - 0.055f;
    CHECK(std::fabs(outR - expectedSrgb) < 2e-3f);
    std::printf("streamer D3D11 10-bit pipeline, stereo UV clamp, LinearToSrgb (< 2e-3): ok\n");
}

void TestSlicedEncodingConfigAndNvencIdr() {
    // 1. Config synthesis gating: >= 40 Mbps selects 4 HEVC or 2 AV1 slices; otherwise 1.
    {
        rcs::Settings pc;
        rcs::ClientStreamSettings st;
        pc.vrBitrateMbps = 100;
        pc.pcBitrateWins = true;
        pc.vrSlicedEncoding = false;
        auto bOff = rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, false, false, 100, 1280, 1280, 72.f);
        CHECK(bOff.cfg.sliceCount == 1);

        pc.vrSlicedEncoding = true;
        auto bHevc = rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, false, false, 100, 1280, 1280, 72.f);
        CHECK(bHevc.cfg.sliceCount == 4);

        auto bAv1 = rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::AV1, false, false, 100, 1280, 1280, 72.f);
        CHECK(bAv1.cfg.sliceCount == 2);

        pc.vrBitrateMbps = 30;
        auto bLow = rcs::BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, false, false, 100, 1280, 1280, 72.f);
        CHECK(bLow.cfg.sliceCount == 1);
    }

    // 2. Real GPU NVENC 4-slice HEVC IDR NAL verification (if NVIDIA hardware adapter is present).
    ComPtr<IDXGIFactory1> factory;
    if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return;
    ComPtr<IDXGIAdapter1> nvAdapter;
    for (UINT i = 0;; i++) {
        ComPtr<IDXGIAdapter1> a;
        if (factory->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
        DXGI_ADAPTER_DESC1 desc{};
        a->GetDesc1(&desc);
        if (desc.VendorId == 0x10DE && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
            nvAdapter = a;
            break;
        }
    }
    if (!nvAdapter) {
        std::printf("streamer sliced encoding (config ok, NVENC hardware test skipped: no NVIDIA GPU)\n");
        return;
    }
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (FAILED(D3D11CreateDevice(nvAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
                                 D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
        return;
    }

    constexpr uint32_t kW = 1280, kH = 720;
    D3D11_TEXTURE2D_DESC td{};
    td.Width = kW; td.Height = kH; td.MipLevels = td.ArraySize = 1;
    td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    std::vector<uint8_t> rgba(size_t(kW) * kH * 4, 128);
    D3D11_SUBRESOURCE_DATA init{rgba.data(), kW * 4, 0};
    ComPtr<ID3D11Texture2D> srcTex;
    CHECK(SUCCEEDED(dev->CreateTexture2D(&td, &init, &srcTex)));

    rcs::ColorConverter conv;
    CHECK(conv.Init(dev.Get(), kW, kH, false, false));
    CHECK(conv.Convert(ctx.Get(), srcTex.Get()));
    ctx->Flush();

    auto countHevcIdrSlices = [](const std::vector<uint8_t>& bs) -> std::pair<int, int> {
        int vclSlices = 0, paramSets = 0;
        for (size_t i = 0; i + 4 < bs.size(); i++) {
            size_t hdr = 0;
            if (bs[i] == 0 && bs[i + 1] == 0 && bs[i + 2] == 1) hdr = i + 3;
            else if (i + 5 < bs.size() && bs[i] == 0 && bs[i + 1] == 0 && bs[i + 2] == 0 && bs[i + 3] == 1) hdr = i + 4;
            if (!hdr) continue;
            const int nalType = (bs[hdr] >> 1) & 0x3F;
            if (nalType >= 32 && nalType <= 34) paramSets++;
            if (nalType == 19 || nalType == 20) vclSlices++;
            i = hdr;
        }
        return {paramSets, vclSlices};
    };

    {
        rcs::EncoderConfig ec;
        ec.codec = rc::VideoCodec::HEVC;
        ec.width = kW; ec.height = kH; ec.fps = 72.f;
        ec.bitrateKbps = 80000;
        ec.inputFormat = DXGI_FORMAT_NV12;
        ec.sliceCount = 4;
        ec.splitFrame = false;
        auto enc = rcs::CreateEncoder(dev.Get(), 0x10DE, ec);
        CHECK(enc != nullptr);
        if (enc) {
            rcs::EncodedFrame frame;
            CHECK(enc->Encode(conv.Output(), true, frame));
            CHECK(frame.keyframe);
            const auto [paramSets, slices] = countHevcIdrSlices(frame.data);
            CHECK(paramSets >= 3);
            CHECK(slices == 4);
        }
    }
    {
        // < 40 Mbps must fall back to single slice even if sliceCount == 4 is passed.
        rcs::EncoderConfig ec;
        ec.codec = rc::VideoCodec::HEVC;
        ec.width = kW; ec.height = kH; ec.fps = 72.f;
        ec.bitrateKbps = 30000;
        ec.inputFormat = DXGI_FORMAT_NV12;
        ec.sliceCount = 4;
        ec.splitFrame = false;
        auto enc = rcs::CreateEncoder(dev.Get(), 0x10DE, ec);
        CHECK(enc != nullptr);
        if (enc) {
            rcs::EncodedFrame frame;
            CHECK(enc->Encode(conv.Output(), true, frame));
            const auto [paramSets, slices] = countHevcIdrSlices(frame.data);
            CHECK(paramSets >= 3);
            CHECK(slices == 1);
        }
    }
    {
        if (!rcs::ProbeEncoderCaps(dev.Get(), 0x10DE).av1) {
            std::printf("streamer sliced encoding (config + NVENC HEVC checks ok, AV1 hardware test skipped: encoder reports no AV1)\n");
            return;
        }
        rcs::EncoderConfig ec;
        ec.codec = rc::VideoCodec::AV1;
        ec.width = kW; ec.height = kH; ec.fps = 72.f;
        ec.bitrateKbps = 80000;
        ec.inputFormat = DXGI_FORMAT_NV12;
        ec.sliceCount = 2;
        ec.splitFrame = false;
        auto enc = rcs::CreateEncoder(dev.Get(), 0x10DE, ec);
        CHECK(enc != nullptr);
        if (enc) {
            rcs::EncodedFrame frame;
            CHECK(enc->Encode(conv.Output(), true, frame));
            CHECK(frame.keyframe && !frame.data.empty());
        }
    }
    std::printf("streamer sliced encoding (config + NVENC 4-slice HEVC IDR NAL, AV1 encode & <40M single-slice fallback): ok\n");
}

static std::vector<uint8_t> BuildOscMsg(const std::string& addr, const std::string& tags, const std::vector<float>& floats) {
    auto pushStr = [](std::vector<uint8_t>& out, const std::string& s) {
        out.insert(out.end(), s.begin(), s.end());
        out.push_back(0);
        while (out.size() % 4 != 0) out.push_back(0);
    };
    auto pushBe32 = [](std::vector<uint8_t>& out, uint32_t v) {
        out.push_back(uint8_t((v >> 24) & 0xFF));
        out.push_back(uint8_t((v >> 16) & 0xFF));
        out.push_back(uint8_t((v >> 8) & 0xFF));
        out.push_back(uint8_t(v & 0xFF));
    };
    std::vector<uint8_t> msg;
    pushStr(msg, addr);
    pushStr(msg, tags);
    for (float f : floats) {
        uint32_t bits = 0;
        std::memcpy(&bits, &f, 4);
        pushBe32(msg, bits);
    }
    return msg;
}

static std::vector<uint8_t> BuildOscBundle(const std::vector<std::vector<uint8_t>>& elems) {
    std::vector<uint8_t> b = {'#', 'b', 'u', 'n', 'd', 'l', 'e', 0, 0, 0, 0, 0, 0, 0, 0, 1};
    for (const auto& e : elems) {
        const uint32_t sz = uint32_t(e.size());
        b.push_back(uint8_t((sz >> 24) & 0xFF));
        b.push_back(uint8_t((sz >> 16) & 0xFF));
        b.push_back(uint8_t((sz >> 8) & 0xFF));
        b.push_back(uint8_t(sz & 0xFF));
        b.insert(b.end(), e.begin(), e.end());
    }
    return b;
}

void TestOscEyeReceiverAndSettings() {
    // 1. Settings persistence & port clamp
    {
        rcs::Settings def;
        CHECK(!def.externalEyeTracking);
        CHECK(def.externalEyeOscPort == 9945);
        CHECK(!def.externalEyeInvertX);
        CHECK(!def.externalEyeInvertY);

        rcs::Settings s;
        s.FromJson(rcs::json{{"externalEyeTracking", true},
                             {"externalEyeOscPort", 0},
                             {"externalEyeInvertX", true},
                             {"externalEyeInvertY", true}});
        CHECK(s.externalEyeTracking);
        CHECK(s.externalEyeOscPort == 1024);
        CHECK(s.externalEyeInvertX);
        CHECK(s.externalEyeInvertY);

        s.FromJson(rcs::json{{"externalEyeOscPort", 99999}});
        CHECK(s.externalEyeOscPort == 65535);

        rcs::ClientStreamSettings st;
        st.gazeFoveation = true;
        rcs::Settings externalEyes;
        externalEyes.externalEyeTracking = true;
        auto externalInput = rcs::BuildAutoTuneInput(externalEyes, st, {});
        CHECK(!externalInput.foveaOn);
        // Track C: foveaPossible follows live effectiveEyesTracked (eyesTracked defaults true),
        // not the static externalEyeTracking checkbox.
        CHECK(externalInput.foveaPossible);

        rcs::Settings headsetEyes;
        auto headsetInput = rcs::BuildAutoTuneInput(headsetEyes, st, {});
        CHECK(headsetInput.foveaPossible);

        // Live externalEyesActive 4th-arg truth table.
        {
            rcs::ClientStreamSettings stNoBuiltin = st;
            stNoBuiltin.eyesTracked = false;
            CHECK(!rcs::BuildAutoTuneInput(externalEyes, stNoBuiltin, {}, false).foveaPossible);
            CHECK(rcs::BuildAutoTuneInput(externalEyes, stNoBuiltin, {}, true).foveaPossible);
            CHECK(!rcs::BuildAutoTuneInput(headsetEyes, stNoBuiltin, {}, true).foveaPossible);
            rcs::ClientStreamSettings stNoFovea = stNoBuiltin;
            stNoFovea.gazeFoveation = false;
            CHECK(!rcs::BuildAutoTuneInput(externalEyes, stNoFovea, {}, true).foveaPossible);
        }
    }

    // 2. OSC 1.0 coordinate conversion + invertX/Y
    {
        rcs::OscEyeParserState state;
        rc::GazePayload g{};
        std::string lastAddr;
        float nx = 0.0f, ny = 0.0f;
        bool updated = false;

        auto msg0 = BuildOscMsg("/tracking/eye/CenterPitchYaw", ",ff", {0.0f, 0.0f});
        CHECK(rcs::OscEyeReceiver::ParsePacket(msg0.data(), msg0.size(), false, false, state, g, lastAddr, nx, ny, updated));
        CHECK(updated);
        CHECK(std::fabs(g.gaze[0][0]) < 1e-5f && std::fabs(g.gaze[0][1]) < 1e-5f && std::fabs(g.gaze[0][2] + 1.0f) < 1e-5f);

        auto msgYaw = BuildOscMsg("/tracking/eye/LeftRightPitchYaw", ",ffff", {0.0f, 30.0f, 0.0f, 30.0f});
        CHECK(rcs::OscEyeReceiver::ParsePacket(msgYaw.data(), msgYaw.size(), false, false, state, g, lastAddr, nx, ny, updated));
        CHECK(updated && g.gaze[0][0] > 0.4f && g.gaze[0][2] < -0.5f);
        CHECK(rcs::OscEyeReceiver::ParsePacket(msgYaw.data(), msgYaw.size(), true, false, state, g, lastAddr, nx, ny, updated));
        CHECK(updated && g.gaze[0][0] < -0.4f);

        auto msgPitch = BuildOscMsg("/tracking/eye/CenterPitchYaw", ",ff", {20.0f, 0.0f});
        CHECK(rcs::OscEyeReceiver::ParsePacket(msgPitch.data(), msgPitch.size(), false, false, state, g, lastAddr, nx, ny, updated));
        CHECK(updated && g.gaze[0][1] < -0.3f);
        CHECK(rcs::OscEyeReceiver::ParsePacket(msgPitch.data(), msgPitch.size(), false, true, state, g, lastAddr, nx, ny, updated));
        CHECK(updated && g.gaze[0][1] > 0.3f);
    }

    // 3. LeftRightVec (+z flip), FT/v2 params, #bundle, blink hold, and malformed/NaN guards
    {
        rcs::OscEyeParserState state;
        rc::GazePayload g{};
        std::string lastAddr;
        float nx = 0.0f, ny = 0.0f;
        bool updated = false;

        auto vecMsg = BuildOscMsg("/tracking/eye/LeftRightVec", ",ffffff", {0.0f, 0.0f, 1.0f, 0.1f, 0.0f, 0.99f});
        CHECK(rcs::OscEyeReceiver::ParsePacket(vecMsg.data(), vecMsg.size(), false, false, state, g, lastAddr, nx, ny, updated));
        CHECK(updated && g.gaze[0][2] < -0.9f && g.gaze[1][2] < -0.9f);

        // Vec modes must apply offsetX/Y (degrees) & gainX/Y symmetrically to angles, while (0,0,1,1) stays identity
        {
            rcs::OscEyeParserState calState;
            rc::GazePayload cg{};
            std::string cAddr;
            float cnx = 0.0f, cny = 0.0f;
            bool cUpd = false;
            auto centerZero = BuildOscMsg("/tracking/eye/CenterVec", ",fff", {0.0f, 0.0f, -1.0f});
            CHECK(rcs::OscEyeReceiver::ParsePacket(centerZero.data(), centerZero.size(), false, false, calState, cg,
                                                   cAddr, cnx, cny, cUpd, 6.0f, -4.0f, 1.5f, 1.0f));
            CHECK(cUpd && cg.gaze[0][0] > 0.14f && cg.gaze[0][1] < -0.06f && cg.gaze[0][2] < -0.9f);
            CHECK(std::fabs(cg.gaze[0][0] - cg.gaze[1][0]) < 1e-5f);

            auto lrZero = BuildOscMsg("/tracking/eye/LeftRightVec", ",ffffff", {0.0f, 0.0f, -1.0f, 0.0f, 0.0f, -1.0f});
            CHECK(rcs::OscEyeReceiver::ParsePacket(lrZero.data(), lrZero.size(), true, false, calState, cg,
                                                   cAddr, cnx, cny, cUpd, 5.0f, 3.0f, 1.0f, 2.0f));
            CHECK(cUpd && cg.gaze[0][0] < -0.08f && cg.gaze[0][1] > 0.09f && cg.gaze[1][0] < -0.08f);
        }

        auto blinkOn = BuildOscMsg("/tracking/eye/EyesClosedAmount", ",f", {0.95f});
        CHECK(rcs::OscEyeReceiver::ParsePacket(blinkOn.data(), blinkOn.size(), false, false, state, g, lastAddr, nx, ny, updated));
        CHECK(!updated);
        auto heldGaze = BuildOscMsg("/tracking/eye/CenterPitchYaw", ",ff", {-30.0f, -30.0f});
        CHECK(rcs::OscEyeReceiver::ParsePacket(heldGaze.data(), heldGaze.size(), false, false, state, g, lastAddr, nx, ny, updated));
        CHECK(updated);  // held gaze must remain a live external signal
        CHECK(g.gaze[0][2] < -0.9f && std::fabs(g.gaze[0][0]) < 1e-5f &&
              std::fabs(g.gaze[1][0] - 0.1f) < 0.02f);
        CHECK(nx > 0.0f && std::fabs(ny) < 1e-5f);

        auto blinkOff = BuildOscMsg("/tracking/eye/EyesClosedAmount", ",f", {0.0f});
        CHECK(rcs::OscEyeReceiver::ParsePacket(blinkOff.data(), blinkOff.size(), false, false, state, g, lastAddr, nx, ny, updated));
        auto b = BuildOscBundle({
            BuildOscMsg("/avatar/parameters/FT/v2/EyeLeftX", ",f", {0.5f}),
            BuildOscMsg("/avatar/parameters/FT/v2/EyeLeftY", ",f", {0.5f}),
        });
        CHECK(rcs::OscEyeReceiver::ParsePacket(b.data(), b.size(), false, false, state, g, lastAddr, nx, ny, updated));
        CHECK(updated && g.gaze[0][0] > 0.2f && g.gaze[0][1] > 0.1f);

        // Malformed / truncated / NaN
        CHECK(!rcs::OscEyeReceiver::ParsePacket(nullptr, 0, false, false, state, g, lastAddr, nx, ny, updated));
        const uint8_t noNul[] = {'/', 't', 'e', 's', 't', 'a', 'b', 'c'};
        CHECK(!rcs::OscEyeReceiver::ParsePacket(noNul, sizeof(noNul), false, false, state, g, lastAddr, nx, ny, updated));
        auto nanMsg = BuildOscMsg("/tracking/eye/CenterPitchYaw", ",ff", {std::numeric_limits<float>::quiet_NaN(), 0.0f});
        CHECK(!rcs::OscEyeReceiver::ParsePacket(nanMsg.data(), nanMsg.size(), false, false, state, g, lastAddr, nx, ny, updated));
    }

    // 4. PaperTracker native 72-byte /papertracker/gaze/v1 (,iiiffffff)
    {
        auto buildPtV1 = [](uint32_t seq, uint32_t flags, int32_t ageUs, float ly, float lp, float ry, float rp, float fy, float fp) {
            std::vector<uint8_t> p = {'/', 'p', 'a', 'p', 'e', 'r', 't', 'r', 'a', 'c', 'k', 'e', 'r', '/', 'g', 'a', 'z', 'e',
                                      '/', 'v', '1', 0, 0, 0, ',', 'i', 'i', 'i', 'f', 'f', 'f', 'f', 'f', 'f', 0, 0};
            auto pushBe32 = [&](uint32_t v) {
                p.push_back(uint8_t((v >> 24) & 0xFF));
                p.push_back(uint8_t((v >> 16) & 0xFF));
                p.push_back(uint8_t((v >> 8) & 0xFF));
                p.push_back(uint8_t(v & 0xFF));
            };
            auto pushF = [&](float f) {
                uint32_t b = 0;
                std::memcpy(&b, &f, 4);
                pushBe32(b);
            };
            pushBe32(seq);
            pushBe32(flags);
            pushBe32(uint32_t(ageUs));
            pushF(ly); pushF(lp); pushF(ry); pushF(rp); pushF(fy); pushF(fp);
            return p;
        };
        rcs::OscEyeParserState state;
        rc::GazePayload g{};
        std::string lastAddr;
        float nx = 0.0f, ny = 0.0f;
        bool updated = false;
        auto pt1 = buildPtV1(1, 0x3u, 500, 30.0f, 20.0f, 30.0f, 20.0f, 30.0f, 20.0f);
        CHECK(pt1.size() == 72);
        CHECK(rcs::OscEyeReceiver::ParsePacket(pt1.data(), pt1.size(), false, false, state, g, lastAddr, nx, ny, updated));
        CHECK(updated && lastAddr == "/papertracker/gaze/v1");
        CHECK(g.gaze[0][0] > 0.4f && g.gaze[0][1] > 0.25f && g.gaze[0][2] < -0.5f);  // yaw right (+x), pitch up (+y)

        auto ptRepeated = buildPtV1(1, 0x3u, 500, -30.0f, -20.0f, -30.0f, -20.0f, -30.0f, -20.0f);
        CHECK(rcs::OscEyeReceiver::ParsePacket(ptRepeated.data(), ptRepeated.size(), false, false, state, g, lastAddr, nx, ny, updated));
        CHECK(!updated);
        CHECK(state.isRepeatedGaze);
        CHECK(g.gaze[0][0] > 0.4f && g.gaze[0][1] > 0.25f);

        // Test offset and gain adjustment
        {
            rcs::OscEyeParserState offsetState;
            rc::GazePayload og{};
            std::string oAddr;
            float onx = 0.f, ony = 0.f;
            bool oUpdated = false;
            auto ptOffset = buildPtV1(10, 0x3u, 500, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f);
            CHECK(rcs::OscEyeReceiver::ParsePacket(ptOffset.data(), ptOffset.size(), false, false, offsetState, og, oAddr, onx, ony, oUpdated,
                                                   5.0f, -3.0f, 1.2f, 1.0f));
            CHECK(oUpdated);
            CHECK(og.gaze[0][0] > 0.05f);  // yaw adjusted to +6.0 deg -> gaze[0][0] > 0
        }

        // 5. OscSubscribeScheduler state machine (1.5s -> 2s capped backoff ladder,
        //    3000 ms gaze timeout, WSAECONNRESET 1.5 s floor, idle ephemeral port rotation)
        {
            using rcs::OscSubscribeScheduler;
            constexpr int64_t ms = 1'000'000LL;
            constexpr int64_t sec = 1'000'000'000LL;

            // Inactive resubscribe backoff ladder: 1.5s -> 2s -> 2s -> 2s (cap 2s, under the ~3s lease).
            OscSubscribeScheduler sched;
            CHECK(sched.ShouldSubscribe(10 * sec));
            sched.OnSubscribeSent(10 * sec);
            CHECK(!sched.ShouldSubscribe(10 * sec + 1500 * ms - 1));
            CHECK(sched.ShouldSubscribe(10 * sec + 1500 * ms));
            sched.OnSubscribeSent(10 * sec + 1500 * ms);
            CHECK(!sched.ShouldSubscribe(10 * sec + 1500 * ms + 2000 * ms - 1));
            CHECK(sched.ShouldSubscribe(10 * sec + 1500 * ms + 2000 * ms));
            sched.OnSubscribeSent(10 * sec + 3500 * ms);
            CHECK(!sched.ShouldSubscribe(10 * sec + 3500 * ms + 2000 * ms - 1));
            CHECK(sched.ShouldSubscribe(10 * sec + 3500 * ms + 2000 * ms));
            sched.OnSubscribeSent(10 * sec + 5500 * ms);
            CHECK(!sched.ShouldSubscribe(10 * sec + 5500 * ms + 2 * sec - 1));
            CHECK(sched.ShouldSubscribe(10 * sec + 5500 * ms + 2 * sec));
            sched.OnSubscribeSent(10 * sec + 7500 * ms);
            CHECK(!sched.ShouldSubscribe(10 * sec + 7500 * ms + 2 * sec - 1));  // capped at 2 s
            CHECK(sched.ShouldSubscribe(10 * sec + 7500 * ms + 2 * sec));

            // First valid packet activates, resets the ladder and stretches renewal to 1 s.
            CHECK(sched.OnPacketReceived(10 * sec + 7500 * ms + 10 * ms));
            CHECK(sched.active && sched.backoffStep == 0);
            CHECK(!sched.OnPacketReceived(10 * sec + 7500 * ms + 26 * ms));
            sched.OnSubscribeSent(12 * sec);
            CHECK(!sched.ShouldSubscribe(12 * sec + 999 * ms));
            CHECK(sched.ShouldSubscribe(13 * sec));
            CHECK(sched.backoffStep == 0);  // active renewals do not advance the inactive ladder
            CHECK(!sched.ShouldRebindSocket(14 * sec));

            // Active -> inactive timeout (strictly > kActiveTimeoutNs = 3000 ms): first retry +1.5 s.
            const int64_t lastValid = 12 * sec + 10 * ms;
            CHECK(!sched.OnPacketReceived(lastValid));
            const int64_t timeoutBoundary = lastValid + OscSubscribeScheduler::kActiveTimeoutNs;
            CHECK(!sched.OnTimeoutCheck(timeoutBoundary));
            CHECK(sched.active);
            CHECK(sched.OnTimeoutCheck(timeoutBoundary + 1 * ms));
            CHECK(!sched.active);
            const int64_t expiredAt = timeoutBoundary + 1 * ms;
            CHECK(!sched.ShouldSubscribe(expiredAt + 1500 * ms - 1));
            CHECK(sched.ShouldSubscribe(expiredAt + 1500 * ms));
            sched.OnSubscribeSent(expiredAt + 1500 * ms);
            CHECK(!sched.ShouldSubscribe(expiredAt + 1500 * ms + 2000 * ms - 1));
            CHECK(sched.ShouldSubscribe(expiredAt + 1500 * ms + 2000 * ms));

            // WSAECONNRESET: no retry sooner than lastSubscribe + 1.5 s (no busy-spin).
            sched.OnSubscribeSent(20 * sec);
            CHECK(sched.OnPacketReceived(20 * sec + 10 * ms));
            CHECK(sched.OnConnReset(20 * sec + 300 * ms));
            CHECK(!sched.active);
            CHECK(!sched.ShouldSubscribe(20 * sec + 300 * ms));
            CHECK(!sched.ShouldSubscribe(21 * sec + 500 * ms - 1));
            CHECK(sched.ShouldSubscribe(21 * sec + 500 * ms));

            // Idle Subscribe port rotation: 60 s idle -> rebind; empty replies hold it off 60 s;
            // two rebinds push the next window to 5 min; valid gaze resets waiting state.
            OscSubscribeScheduler idle;
            idle.OnSubscribeSent(100 * sec);
            CHECK(!idle.ShouldRebindSocket(100 * sec + OscSubscribeScheduler::kSocketRebindIdleNs - 1));
            const int64_t reboundAt = 100 * sec + OscSubscribeScheduler::kSocketRebindIdleNs;
            CHECK(idle.ShouldRebindSocket(reboundAt));
            idle.OnSocketRebound(reboundAt);
            CHECK(idle.ShouldSubscribe(reboundAt));
            CHECK(!idle.ShouldRebindSocket(reboundAt));
            CHECK(!idle.ShouldRebindSocket(reboundAt + OscSubscribeScheduler::kSocketRebindIdleNs - 1));
            CHECK(idle.ShouldRebindSocket(reboundAt + OscSubscribeScheduler::kSocketRebindIdleNs));

            OscSubscribeScheduler idleBackoff;
            idleBackoff.OnSubscribeSent(200 * sec);
            const int64_t emptyAt = 200 * sec + 5 * ms;
            idleBackoff.OnEmptyPacketReceived(emptyAt);
            CHECK(!idleBackoff.active);
            CHECK(!idleBackoff.ShouldRebindSocket(200 * sec + OscSubscribeScheduler::kSocketRebindIdleNs));
            CHECK(!idleBackoff.ShouldRebindSocket(emptyAt + OscSubscribeScheduler::kSocketRebindIdleNs - 1));
            CHECK(idleBackoff.ShouldRebindSocket(emptyAt + OscSubscribeScheduler::kSocketRebindIdleNs));
            idleBackoff.OnSocketRebound(300 * sec);
            idleBackoff.OnSocketRebound(360 * sec);
            CHECK(!idleBackoff.ShouldRebindSocket(360 * sec + OscSubscribeScheduler::kSocketRebindIdleNs));
            CHECK(idleBackoff.ShouldRebindSocket(360 * sec + OscSubscribeScheduler::kMaxSocketRebindIdleNs));
            CHECK(idleBackoff.OnPacketReceived(400 * sec));
            CHECK(idleBackoff.waitingRebinds == 0 && idleBackoff.lastEmptyPacketNs == 0 &&
                  idleBackoff.backoffStep == 0);

            // P1-8 session pause reset: nextSubscribeNs cleared -> immediate subscribe on resume.
            OscSubscribeScheduler paused;
            paused.OnSubscribeSent(500 * sec);
            paused.waitingRebinds = 2;
            paused.ResetForSessionPause(501 * sec);
            CHECK(paused.ShouldSubscribe(501 * sec));
            CHECK(paused.waitingRebinds == 0 && paused.waitingSinceNs == 0 && !paused.active);
        }

        // Fused-only fallback when left/right valid bits are 0
        auto pt2 = buildPtV1(2, 0x4u, 500, 0.0f, 0.0f, 0.0f, 0.0f, -25.0f, -15.0f);
        CHECK(rcs::OscEyeReceiver::ParsePacket(pt2.data(), pt2.size(), false, false, state, g, lastAddr, nx, ny, updated));
        CHECK(updated && g.gaze[0][0] < -0.3f && g.gaze[0][1] < -0.2f);

        auto ptBlinkOn = BuildOscMsg("/tracking/eye/EyesClosedAmount", ",f", {0.95f});
        CHECK(rcs::OscEyeReceiver::ParsePacket(ptBlinkOn.data(), ptBlinkOn.size(), false, false, state, g, lastAddr, nx, ny, updated));
        CHECK(!updated);
        auto ptDuringBlink = buildPtV1(3, 0x3u, 500, 30.0f, 20.0f, 30.0f, 20.0f, 30.0f, 20.0f);
        CHECK(rcs::OscEyeReceiver::ParsePacket(ptDuringBlink.data(), ptDuringBlink.size(), false, false, state, g, lastAddr, nx, ny, updated));
        CHECK(updated);
        CHECK(g.gaze[0][0] < -0.3f && g.gaze[0][1] < -0.2f);  // native gaze must also hold the last valid blink gaze

        auto ptBlinkOff = BuildOscMsg("/tracking/eye/EyesClosedAmount", ",f", {0.0f});
        CHECK(rcs::OscEyeReceiver::ParsePacket(ptBlinkOff.data(), ptBlinkOff.size(), false, false, state, g, lastAddr, nx, ny, updated));
        auto ptAfterBlink = buildPtV1(4, 0x3u, 500, 30.0f, 20.0f, 30.0f, 20.0f, 30.0f, 20.0f);
        CHECK(rcs::OscEyeReceiver::ParsePacket(ptAfterBlink.data(), ptAfterBlink.size(), false, false, state, g, lastAddr, nx, ny, updated));
        CHECK(updated && g.gaze[0][0] > 0.4f && g.gaze[0][1] > 0.25f);

        // Active -> inactive / WSAECONNRESET / port rotation resets the parser state.
        // A stale blink-hold flag must not freeze a newly connected PaperTracker gaze.
        CHECK(rcs::OscEyeReceiver::ParsePacket(ptBlinkOn.data(), ptBlinkOn.size(), false, false, state, g, lastAddr, nx, ny, updated));
        state = {};
        auto ptReconnect = buildPtV1(5, 0x3u, 500, -30.0f, -20.0f, -30.0f, -20.0f, -30.0f, -20.0f);
        CHECK(rcs::OscEyeReceiver::ParsePacket(ptReconnect.data(), ptReconnect.size(), false, false, state, g, lastAddr, nx, ny, updated));
        CHECK(updated && g.gaze[0][0] < -0.3f && g.gaze[0][1] < -0.2f);

        rcs::OscEyeParserState zeroSequenceState;
        auto ptZeroFirst = buildPtV1(0, 0x3u, 500, 30.0f, 20.0f, 30.0f, 20.0f, 30.0f, 20.0f);
        CHECK(rcs::OscEyeReceiver::ParsePacket(ptZeroFirst.data(), ptZeroFirst.size(), false, false, zeroSequenceState, g, lastAddr, nx, ny, updated));
        CHECK(updated);
        auto ptZeroSecond = buildPtV1(0, 0x3u, 500, -30.0f, -20.0f, -30.0f, -20.0f, -30.0f, -20.0f);
        CHECK(rcs::OscEyeReceiver::ParsePacket(ptZeroSecond.data(), ptZeroSecond.size(), false, false, zeroSequenceState, g, lastAddr, nx, ny, updated));
        CHECK(updated && g.gaze[0][0] < -0.3f && g.gaze[0][1] < -0.2f);
    }

    // 5. Large finite gaze vectors (scale-first normalization) & non-finite calibration guards
    {
        rcs::OscEyeParserState state;
        rc::GazePayload g{};
        std::string lastAddr;
        float nx = 0.0f, ny = 0.0f;
        bool updated = false;
        auto hugeVec = BuildOscMsg("/tracking/eye/CenterVec", ",fff", {1.0e25f, 0.0f, -2.0e25f});
        CHECK(rcs::OscEyeReceiver::ParsePacket(hugeVec.data(), hugeVec.size(), false, false, state, g, lastAddr, nx, ny, updated));
        CHECK(updated && std::isfinite(g.gaze[0][0]) && std::isfinite(g.gaze[0][2]));
        CHECK(g.gaze[0][0] > 0.40f && g.gaze[0][0] < 0.50f && g.gaze[0][2] < -0.85f);

        // Non-finite offset/gain must fall back safely instead of poisoning gaze output.
        auto pyMsg = BuildOscMsg("/tracking/eye/CenterPitchYaw", ",ff", {0.0f, 15.0f});
        const float qnan = std::numeric_limits<float>::quiet_NaN();
        const float inf = std::numeric_limits<float>::infinity();
        CHECK(rcs::OscEyeReceiver::ParsePacket(pyMsg.data(), pyMsg.size(), false, false, state, g, lastAddr, nx, ny, updated,
                                               qnan, inf, qnan, -inf));
        CHECK(updated && std::isfinite(g.gaze[0][0]) && g.gaze[0][0] > 0.2f && g.gaze[0][2] < -0.9f);
    }
    std::printf("streamer OSC eye receiver (OSC 1.0, #bundle, blink hold, malformed guards, port clamp): ok\n");
}

void TestOscEyeMultiSourceHotplug() {
    // Phase 2 Track B: multi-source Subscribe + Listen WSAPoll worker, priority arbitration,
    // per-source parser isolation, Listen hard isolation, WSAEADDRINUSE fixed-port recovery,
    // backoff ladder 1.5s->2s (cap 2 s), 3000 ms timeout and P1-8 session pause.
    CHECK(rcs_osc_hotplug_test::RunAll() == 0);
}

void TestPresetLatencyBudget() {
    CHECK(rcs::NextLowerPreset(3) == 2);
    CHECK(rcs::NextLowerPreset(2) == 1);
    CHECK(rcs::NextLowerPreset(1) == 1);
    CHECK(rcs::NextLowerPreset(4) == 4);
    for (double hz : {60.0, 72.0, 80.0, 90.0, 120.0, 144.0}) {
        const double threshold = rcs::PresetLatencyThresholdMs(hz);
        CHECK(std::abs(threshold - 550.0 / hz) < 1e-9);
        rcs::PresetLatencyGate gate;
        CHECK(gate.Observe(3, threshold, hz) == 3);
        CHECK(gate.Observe(3, threshold + 0.001, hz) == 3);
        CHECK(gate.Observe(3, threshold, hz) == 3);
        CHECK(gate.Observe(3, threshold + 0.001, hz) == 3);
        CHECK(gate.Observe(3, threshold + 0.001, hz) == 2);
        CHECK(gate.Observe(2, threshold + 0.001, hz) == 2);
        CHECK(gate.Observe(2, threshold + 0.001, hz) == 1);
        CHECK(gate.Observe(1, threshold + 0.001, hz) == 1);
    }
    rcs::PresetLatencyGate invalid;
    CHECK(invalid.Observe(3, 100.0, 0.0) == 3);
    CHECK(invalid.Observe(3, NAN, 72.0) == 3);
    // Initial NVENC preset selection by throughput, bit depth, and engine count.
    CHECK(rcs::ChooseInitialNvencPreset(true, true, 1, 3840, 2160, 60.0f, true) == 4);
    CHECK(rcs::ChooseInitialNvencPreset(false, false, 1, 2880, 1504, 72.0f, false) == 1);
    CHECK(rcs::ChooseInitialNvencPreset(false, true, 1, 2880, 1504, 72.0f, false) == 3);
    CHECK(rcs::ChooseInitialNvencPreset(false, true, 1, 2816, 1408, 72.0f, true) == 2);
    CHECK(rcs::ChooseInitialNvencPreset(false, true, 1, 3072, 1536, 72.0f, true) == 2);
    CHECK(rcs::ChooseInitialNvencPreset(false, true, 1, 3648, 1920, 90.0f, true) == 1);
    CHECK(rcs::ChooseInitialNvencPreset(false, true, 1, 5312, 2784, 90.0f, true) == 1);
    CHECK(rcs::ChooseInitialNvencPreset(false, true, 2, 3648, 1920, 90.0f, true) == 2);
    CHECK(rcs::ChooseInitialNvencPreset(false, true, 2, 3072, 1536, 72.0f, true) == 3);
    std::printf("streamer NVENC preset threshold, initial choice, and hysteresis: ok\n");
}

// Verify MfEncoder rejects null/zero/uninitialized inputs and clamps extreme bitrates.
// Guards against null-pointer crashes and 32-bit rate wrap in the MF fallback path.
// Called by main() in rincast-streamer-tests.
void TestMfEncoderBounds() {
    auto enc = rcs::CreateMfEncoder();
    CHECK(enc != nullptr);
    if (!enc) return;
    rcs::EncoderConfig cfg{};
    cfg.width = 1280;
    cfg.height = 720;
    cfg.fps = 72.0f;
    CHECK(!enc->Init(nullptr, cfg));

    ComPtr<ID3D11DeviceContext> ctx;
    auto dev = CreateHardwareOrWarpDevice(ctx);
    if (dev) {
        rcs::EncoderConfig zeroW = cfg;
        zeroW.width = 0;
        CHECK(!enc->Init(dev.Get(), zeroW));
        rcs::EncoderConfig zeroH = cfg;
        zeroH.height = 0;
        CHECK(!enc->Init(dev.Get(), zeroH));
        rcs::EncoderConfig oddW = cfg;
        oddW.width = 1281;
        CHECK(!enc->Init(dev.Get(), oddW));
        rcs::EncoderConfig oddH = cfg;
        oddH.height = 721;
        CHECK(!enc->Init(dev.Get(), oddH));
    }
    rcs::EncodedFrame out;
    CHECK(!enc->Encode(nullptr, false, out));
    enc->SetBitrate(10'000'000u);
    CHECK(enc->Config().bitrateKbps <= 4'000'000u);

    // Non-NVENC/AMF/NVENC config sanitization & AMF rate bounds.
    {
        rcs::EncoderConfig bad = cfg;
        bad.width = 1921;
        CHECK(!rcs::ValidateAndSanitizeEncoderConfig(bad));

        rcs::EncoderConfig h264Ten = cfg;
        h264Ten.codec = rc::VideoCodec::H264;
        h264Ten.tenBit = true;
        h264Ten.fps = std::numeric_limits<float>::quiet_NaN();
        h264Ten.bitrateKbps = 9'000'000u;
        CHECK(rcs::ValidateAndSanitizeEncoderConfig(h264Ten));
        CHECK(!h264Ten.tenBit && h264Ten.fps == 60.0f && h264Ten.bitrateKbps == 4'000'000u);

        rcs::EncoderConfig amfIn{};
        amfIn.width = 1920;
        amfIn.height = 1080;
        amfIn.fps = 0.0f;
        amfIn.bitrateKbps = 0u;
        const rcs::AmfRateParams ap = rcs::DeriveAmfParams(amfIn);
        CHECK(ap.frameRateNum == 60000u && ap.vbvBufferBytes >= 1000 && ap.targetBps == 0);

        // RS-05 AMF capped VBR: peak stays the ceiling, average defaults to 100% of the
        // ceiling, explicit vbrAveragePercent scales only targetBps (never peak or VBV),
        // and CBR pins target == peak regardless of vbrAveragePercent.
        rcs::EncoderConfig vbrCfg{};
        vbrCfg.bitrateKbps = 50'000u;
        vbrCfg.fps = 90.0f;
        vbrCfg.cappedVbr = true;
        const rcs::AmfRateParams vpDef = rcs::DeriveAmfParams(vbrCfg);
        CHECK(vpDef.peakBps == 50'000'000LL && vpDef.targetBps == 50'000'000LL);
        vbrCfg.vbrAveragePercent = 60u;
        const rcs::AmfRateParams vpAvg = rcs::DeriveAmfParams(vbrCfg);
        CHECK(vpAvg.peakBps == 50'000'000LL && vpAvg.targetBps == 30'000'000LL);
        CHECK(vpAvg.vbvBufferBytes == vpDef.vbvBufferBytes);
        vbrCfg.cappedVbr = false;
        const rcs::AmfRateParams cpAvg = rcs::DeriveAmfParams(vbrCfg);
        CHECK(cpAvg.targetBps == 50'000'000LL && cpAvg.peakBps == 50'000'000LL);
        vbrCfg.cappedVbr = true;
        vbrCfg.bitrateKbps = 99'000'000u;  // above the 4,000,000 kbps ceiling
        vbrCfg.vbrAveragePercent = 250u;   // clamped defensively to 100%
        const rcs::AmfRateParams vpClamp = rcs::DeriveAmfParams(vbrCfg);
        CHECK(vpClamp.peakBps == 4'000'000'000LL && vpClamp.targetBps == 4'000'000'000LL);

        auto amf = rcs::CreateAmfEncoder();
        CHECK(amf != nullptr);
        if (amf) {
            CHECK(!amf->Init(nullptr, cfg));
            if (dev) {
                rcs::EncoderConfig odd = cfg;
                odd.width = 1281;
                CHECK(!amf->Init(dev.Get(), odd));
            }
            CHECK(!amf->Encode(nullptr, false, out));
            amf->SetBitrate(9'000'000u);
            CHECK(amf->Config().bitrateKbps == 4'000'000u);
        }

        auto nvenc = rcs::CreateNvencEncoder();
        CHECK(nvenc != nullptr);
        if (nvenc) {
            CHECK(!nvenc->Init(nullptr, cfg));
            if (dev) {
                rcs::EncoderConfig odd = cfg;
                odd.height = 721;
                CHECK(!nvenc->Init(dev.Get(), odd));
            }
            CHECK(!nvenc->Encode(nullptr, false, out));
        }
    }
    std::printf("streamer MF/AMF/NVENC encoder boundary & sanitization guards: ok\n");
}

// Verify ConsumeWheelDelta resists NaN/Inf/huge deltas and SanitizeFaceGaze clears non-finite rays.
// Prevents permanent wheel accumulator poisoning and NaN propagation into RinCastFaceTracking SHM.
// Called by main() in rincast-streamer-tests.
void TestInputWheelAndFaceShareSanitize() {
    float accum = 0.f;
    int32_t step = 0;
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    const float inf = std::numeric_limits<float>::infinity();

    // Fractional notches accumulate until |accum| >= 10.
    CHECK(!rcs::input::ConsumeWheelDelta(accum, 0.05f, step));
    CHECK(step == 0 && accum > 5.9f && accum < 6.1f);
    CHECK(rcs::input::ConsumeWheelDelta(accum, 0.05f, step));
    CHECK(step == 12 && std::fabs(accum) < 0.01f);

    // Non-finite delta must be ignored without poisoning accum.
    CHECK(!rcs::input::ConsumeWheelDelta(accum, qnan, step));
    CHECK(std::isfinite(accum));
    CHECK(!rcs::input::ConsumeWheelDelta(accum, inf, step));
    CHECK(std::isfinite(accum));

    // Poisoned accum recovers cleanly; extreme finite delta is clamped without LONG overflow.
    accum = qnan;
    CHECK(rcs::input::ConsumeWheelDelta(accum, 1e9f, step));
    CHECK(step > 0 && step <= 32760 && std::isfinite(accum));

    // FaceShare gaze sanitization.
    const float validGaze[3] = {0.1f, -0.2f, -0.97f};
    float out[3] = {9.f, 9.f, 9.f};
    CHECK(rcs::SanitizeFaceGaze(validGaze, out));
    CHECK(out[0] == 0.1f && out[1] == -0.2f && out[2] == -0.97f);

    const float badGaze[3] = {0.1f, qnan, -0.97f};
    CHECK(!rcs::SanitizeFaceGaze(badGaze, out));
    CHECK(out[0] == 0.f && out[1] == 0.f && out[2] == 0.f);

    const float infGaze[3] = {inf, 0.f, -1.f};
    CHECK(!rcs::SanitizeFaceGaze(infGaze, out));
    CHECK(out[0] == 0.f && out[1] == 0.f && out[2] == 0.f);
    CHECK(!rcs::SanitizeFaceGaze(nullptr, out));
    std::printf("streamer input wheel & FaceShare sanitize guards: ok\n");
}

// P1-2: queue freshness for input that waited while the CaptureHost pipe was down.
// Stale presses/clicks are dropped (releases never expire), stale Ctrl+Alt+Del requests drop.
void TestInputQueueFreshness() {
    using namespace rcs::input;
    auto key = [](WORD vk, bool down) {
        INPUT in{};
        in.type = INPUT_KEYBOARD;
        in.ki.wVk = vk;
        in.ki.dwFlags = down ? 0 : KEYEVENTF_KEYUP;
        return in;
    };
    auto mouseButton = [](DWORD flags) {
        INPUT in{};
        in.type = INPUT_MOUSE;
        in.mi.dwFlags = flags;
        return in;
    };

    // BatchExpired: no release event -> stale after kStaleInputMs (500 fresh, 501 stale);
    // batches with a release never expire; zero / huge ages and backward clocks are safe.
    const QueuedInputBatch press{{key('A', true)}, 1000};
    CHECK(!BatchExpired(press, 1000));
    CHECK(!BatchExpired(press, 1500));   // age == 500: still fresh
    CHECK(BatchExpired(press, 1501));    // age == 501: stale
    CHECK(!BatchExpired(press, 900));    // clock went backwards: not expired
    const QueuedInputBatch pressAtZero{{mouseButton(MOUSEEVENTF_LEFTDOWN)}, 0};
    CHECK(!BatchExpired(pressAtZero, 0));
    CHECK(!BatchExpired(pressAtZero, 500));
    CHECK(BatchExpired(pressAtZero, 501));
    CHECK(BatchExpired(pressAtZero, 10'000'000));  // huge age
    const QueuedInputBatch releaseOnly{{key('A', false)}, 1000};
    CHECK(!BatchExpired(releaseOnly, 1000 + kStaleInputMs + 1));
    CHECK(!BatchExpired(releaseOnly, 10'000'000));  // releases never expire
    const QueuedInputBatch releaseAtZero{{mouseButton(MOUSEEVENTF_LEFTUP)}, 0};
    CHECK(!BatchExpired(releaseAtZero, 10'000'000));

    // PruneStaleBatch: fresh kept intact; stale batch dropped whole; stale mixed batch keeps
    // only its release events; stale release-only batch keeps everything.
    {
        const PrunedInputBatch fresh = PruneStaleBatch(QueuedInputBatch{{key('A', true), key('B', true)}, 1000}, 1500);
        CHECK(fresh.inputs.size() == 2 && fresh.dropped == 0 && fresh.oldestDroppedAgeMs == 0);
        const PrunedInputBatch stale = PruneStaleBatch(QueuedInputBatch{{key('A', true), key('B', true)}, 1000}, 1501);
        CHECK(stale.inputs.empty() && stale.dropped == 2 && stale.oldestDroppedAgeMs == 501);
        const PrunedInputBatch mixed = PruneStaleBatch(
            QueuedInputBatch{{key('A', true), key('A', false), mouseButton(MOUSEEVENTF_MOVE)}, 1000}, 4000);
        CHECK(mixed.inputs.size() == 1 && mixed.inputs[0].type == INPUT_KEYBOARD &&
              (mixed.inputs[0].ki.dwFlags & KEYEVENTF_KEYUP) != 0);
        CHECK(mixed.dropped == 2 && mixed.oldestDroppedAgeMs == 3000);
        const PrunedInputBatch releases =
            PruneStaleBatch(QueuedInputBatch{{key('A', false), mouseButton(MOUSEEVENTF_RIGHTUP)}, 1000}, 99'000);
        CHECK(releases.inputs.size() == 2 && releases.dropped == 0 && releases.oldestDroppedAgeMs == 0);
    }

    // HasFreshQueuedInput: stale batches alone must not keep the "input refused" card on;
    // any fresh batch or a batch with a release (never expires) keeps it worth sending.
    {
        std::deque<QueuedInputBatch> q;
        CHECK(!HasFreshQueuedInput(q, 5000));
        q.push_back(QueuedInputBatch{{key('A', true)}, 1000});
        CHECK(!HasFreshQueuedInput(q, 5000));  // stale, no release
        q.push_back(QueuedInputBatch{{key('B', true)}, 4900});
        CHECK(HasFreshQueuedInput(q, 5000));   // one fresh batch
        q.pop_back();
        q.push_back(QueuedInputBatch{{key('A', false)}, 1000});
        CHECK(HasFreshQueuedInput(q, 5000));   // release event never expires
    }

    // SasRequestFresh: 0 = no request; age <= 2000 ms fresh, > 2000 ms stale, backward clock safe.
    CHECK(!SasRequestFresh(0, 5000));
    CHECK(SasRequestFresh(1000, 1000));
    CHECK(SasRequestFresh(1000, 3000));   // age == 2000: still fresh
    CHECK(!SasRequestFresh(1000, 3001));  // age == 2001: dropped
    CHECK(SasRequestFresh(5000, 4000));   // clock went backwards
    CHECK(!SasRequestFresh(1000, 10'000'000));

    // SameReleaseInput: matches equivalent keyboard/mouse releases and distinguishes XBUTTON1/2.
    {
        INPUT x1{};
        x1.type = INPUT_MOUSE;
        x1.mi.dwFlags = MOUSEEVENTF_XUP;
        x1.mi.mouseData = XBUTTON1;
        INPUT x2 = x1;
        x2.mi.mouseData = XBUTTON2;
        CHECK(SameReleaseInput(key('A', false), key('A', false)));
        CHECK(!SameReleaseInput(key('A', false), key('B', false)));
        CHECK(!SameReleaseInput(key('A', true), key('A', false)));
        CHECK(SameReleaseInput(mouseButton(MOUSEEVENTF_MIDDLEUP), mouseButton(MOUSEEVENTF_MIDDLEUP)));
        CHECK(!SameReleaseInput(x1, x2));
    }

    // StripNonReleasesInQueue: keeps all releases in order while removing presses/moves/wheels.
    {
        std::deque<QueuedInputBatch> q;
        q.push_back(QueuedInputBatch{{key('A', true), mouseButton(MOUSEEVENTF_LEFTDOWN)}, 1000});
        q.push_back(QueuedInputBatch{{key('A', true), key('A', false), mouseButton(MOUSEEVENTF_MOVE)}, 1001});
        q.push_back(QueuedInputBatch{{mouseButton(MOUSEEVENTF_MIDDLEUP)}, 1002});
        const size_t stripped = StripNonReleasesInQueue(q);
        CHECK(stripped == 4);
        CHECK(q.size() == 2);
        CHECK(q[0].inputs.size() == 1 && IsReleaseInput(q[0].inputs[0]) && q[0].inputs[0].type == INPUT_KEYBOARD);
        CHECK(q[1].inputs.size() == 1 && (q[1].inputs[0].mi.dwFlags & MOUSEEVENTF_MIDDLEUP) != 0);
    }

    // StripMatchingQueuedDowns: removes only matching DOWN events so local UP beats async reconnect.
    {
        INPUT x1Down{};
        x1Down.type = INPUT_MOUSE;
        x1Down.mi.dwFlags = MOUSEEVENTF_XDOWN;
        x1Down.mi.mouseData = XBUTTON1;
        INPUT x2Down = x1Down;
        x2Down.mi.mouseData = XBUTTON2;
        INPUT x1Up{};
        x1Up.type = INPUT_MOUSE;
        x1Up.mi.dwFlags = MOUSEEVENTF_XUP;
        x1Up.mi.mouseData = XBUTTON1;

        std::deque<QueuedInputBatch> q;
        q.push_back(QueuedInputBatch{{key('A', true), key('B', true), mouseButton(MOUSEEVENTF_MIDDLEDOWN)}, 1000});
        q.push_back(QueuedInputBatch{{x1Down, x2Down}, 1001});
        CHECK(StripMatchingQueuedDowns(q, key('A', false)) == 1);
        CHECK(q[0].inputs.size() == 2);
        CHECK(StripMatchingQueuedDowns(q, mouseButton(MOUSEEVENTF_MIDDLEUP)) == 1);
        CHECK(q[0].inputs.size() == 1 && q[0].inputs[0].ki.wVk == 'B');
        CHECK(StripMatchingQueuedDowns(q, x1Up) == 1);
        CHECK(q[1].inputs.size() == 1 && q[1].inputs[0].mi.mouseData == XBUTTON2);
        // Non-release input must be ignored cleanly.
        CHECK(StripMatchingQueuedDowns(q, key('B', true)) == 0);
        CHECK(q[0].inputs.size() == 1);
    }
    std::printf("streamer input queue freshness (P1-2): stale batches, releases, SAS age ok\n");
}

// Verifies WinHTTP helper guards for method tokens, CRLF header injection, timeout bounds, and body read caps.
// Ensures malformed requests or oversized responses are rejected before allocating or blocking in WinHTTP.
// Called by main() in rincast-streamer-tests.
void TestHttpValidationGuards() {
    CHECK(rcs::IsValidHttpToken("GET"));
    CHECK(rcs::IsValidHttpToken("POST"));
    CHECK(!rcs::IsValidHttpToken(""));
    CHECK(!rcs::IsValidHttpToken("GET\r\nX-Evil: 1"));
    CHECK(!rcs::IsValidHttpToken("BAD METHOD"));
    CHECK(!rcs::IsValidHttpToken("G/T"));

    CHECK(!rcs::HasHeaderInjection("abc.def-123_XYZ"));
    CHECK(rcs::HasHeaderInjection("tok\r\nX-Injected: yes"));
    CHECK(rcs::HasHeaderInjection("tok\nbar"));
    CHECK(rcs::HasHeaderInjection(std::string("tok\0bar", 7)));

    CHECK(rcs::IsSafeHttpUrl("https://api.rincast.invalid/v1/pcs"));
    CHECK(!rcs::IsSafeHttpUrl(""));
    CHECK(!rcs::IsSafeHttpUrl("http://127.0.0.1:8080/path\r\nX-Evil: 1"));
    CHECK(!rcs::IsSafeHttpUrl("http://127.0.0.1:8080/path\n"));
    CHECK(!rcs::IsSafeHttpUrl(std::string("http://127.0.0.1:8080/path\0evil", 31)));

    CHECK(rcs::ClampHttpTimeoutMs(0) == 15000);
    CHECK(rcs::ClampHttpTimeoutMs(-500) == 15000);
    CHECK(rcs::ClampHttpTimeoutMs(10) == 100);
    CHECK(rcs::ClampHttpTimeoutMs(7000) == 7000);
    CHECK(rcs::ClampHttpTimeoutMs(999999) == 120000);

    CHECK(rcs::ClampHttpReadSize(0, 1024, 4096) == 1024);
    CHECK(rcs::ClampHttpReadSize(3000, 2000, 4096) == 1096);
    CHECK(rcs::ClampHttpReadSize(4096, 512, 4096) == 0);
    CHECK(rcs::ClampHttpReadSize(5000, 512, 4096) == 0);
    CHECK(rcs::ClampHttpReadSize(0, 0, 4096) == 0);
    std::printf("streamer HTTP validation & read-cap guards: ok\n");
}

// Verifies SSDP LOCATION extraction and UPnP controlURL resolution under malformed and LF-only inputs.
// Guards against cross-line header swallowing, npos+3 wraparound, and non-HTTP scheme injection.
// Called by main() in rincast-streamer-tests.
void TestPortMapperParsingGuards() {
    const std::string base = std::string("http") + "://router.invalid:5000";
    const std::string descUrl = base + "/rootDesc.xml";
    const std::string crlf = "HTTP/1.1 200 OK\r\nLOCATION: " + descUrl + "  \r\nSERVER: Test\r\n";
    CHECK(rcs::ExtractSsdpLocation(crlf) == descUrl);

    // LF-only header followed by a later CRLF line must not swallow the next header.
    const std::string lfOnly = "HTTP/1.1 200 OK\nLocation: " + base + "/igd.xml\nST: upnp:rootdevice\r\n";
    CHECK(rcs::ExtractSsdpLocation(lfOnly) == base + "/igd.xml");

    // Non-HTTP schemes must be rejected.
    CHECK(rcs::ExtractSsdpLocation("HTTP/1.1 200 OK\r\nLocation: file:///etc/passwd\r\n").empty());
    CHECK(rcs::ExtractSsdpLocation("HTTP/1.1 200 OK\r\nST: upnp:rootdevice\r\n").empty());

    // Relative, root-relative, and absolute UPnP controlURLs.
    CHECK(rcs::ResolveUpnpControlUrl(descUrl, "/ctl/IPConn") == base + "/ctl/IPConn");
    CHECK(rcs::ResolveUpnpControlUrl(descUrl, "ctl/IPConn") == base + "/ctl/IPConn");
    // RFC 3986 5.2.3/5.2.4: relative control paths resolve inside the description's directory.
    CHECK(rcs::ResolveUpnpControlUrl(base + "/igd/rootDesc.xml", "ctl/IPConn") == base + "/igd/ctl/IPConn");
    CHECK(rcs::ResolveUpnpControlUrl(base + "/igd/rootDesc.xml?x=1", "ctl/IPConn") == base + "/igd/ctl/IPConn");
    CHECK(rcs::ResolveUpnpControlUrl(base + "/igd/desc/rootDesc.xml", "../ctl/IPConn") == base + "/igd/ctl/IPConn");
    CHECK(rcs::ResolveUpnpControlUrl(base + "/igd/rootDesc.xml", "./ctl/IPConn") == base + "/igd/ctl/IPConn");
    CHECK(rcs::ResolveUpnpControlUrl(base + "/rootDesc.xml", "//evil/ctl").empty());
    const std::string absHttps = std::string("https") + "://router.invalid/ctl";
    CHECK(rcs::ResolveUpnpControlUrl(descUrl, " " + absHttps + " ") == absHttps);

    // Malformed location without "://" or bad control scheme must fail closed.
    CHECK(rcs::ResolveUpnpControlUrl("not-a-url/path", "/ctl/IPConn").empty());
    CHECK(rcs::ResolveUpnpControlUrl(descUrl, "file:///evil").empty());
    CHECK(rcs::ResolveUpnpControlUrl(descUrl, "/ctl\r\nInject: 1").empty());
    std::printf("streamer PortMapper SSDP/UPnP parsing guards: ok\n");
}

// Verifies GameLibrary digit/epoch/launch-URL guards and MonitorInfo refresh-rate sanitization.
// Prevents VDF stoll overflow crashes, path traversal, unsafe ShellExecute schemes, and 0 Hz pacing.
// Called by main() in rincast-streamer-tests.
void TestGameLibraryAndMonitorGuards() {
    CHECK(rcs::IsAsciiDigits("620980"));
    CHECK(!rcs::IsAsciiDigits(""));
    CHECK(!rcs::IsAsciiDigits("../123"));
    CHECK(!rcs::IsAsciiDigits("123\x80"));

    int64_t ts = -1;
    CHECK(rcs::ParseSafeEpochSeconds("1732924800", ts) && ts == 1732924800LL);
    CHECK(!rcs::ParseSafeEpochSeconds("999999999999999999999999999", ts));
    CHECK(!rcs::ParseSafeEpochSeconds("-10", ts));
    CHECK(!rcs::ParseSafeEpochSeconds("abc", ts));

    const std::string okLaunch = std::string("steam") + "://launch/620980/VR";
    CHECK(rcs::IsSafeSteamLaunchUrl(okLaunch));
    CHECK(!rcs::IsSafeSteamLaunchUrl(std::string("steam") + "://"));
    CHECK(!rcs::IsSafeSteamLaunchUrl("cmd.exe /c calc"));
    CHECK(!rcs::IsSafeSteamLaunchUrl("file:///C:/Windows/notepad.exe"));
    CHECK(!rcs::IsSafeSteamLaunchUrl(okLaunch + " --evil"));
    CHECK(!rcs::IsSafeSteamLaunchUrl(okLaunch + "\r\n"));

    CHECK(std::fabs(rcs::SanitizeRefreshHz(144000, 1000) - 144.0) < 1e-6);
    CHECK(std::fabs(rcs::SanitizeRefreshHz(59940, 1000) - 59.94) < 1e-6);
    CHECK(std::fabs(rcs::SanitizeRefreshHz(0, 1000) - 60.0) < 1e-6);
    CHECK(std::fabs(rcs::SanitizeRefreshHz(60000, 0) - 60.0) < 1e-6);
    CHECK(std::fabs(rcs::SanitizeRefreshHz(5, 1) - 60.0) < 1e-6);
    CHECK(std::fabs(rcs::SanitizeRefreshHz(5000, 1) - 60.0) < 1e-6);
    std::printf("streamer GameLibrary & MonitorInfo guards: ok\n");
}

// Verifies DesktopCapture cursor-shape buffer bounds checking across color, masked-color, and monochrome formats.
// Prevents heap out-of-bounds reads on truncated, odd-height monochrome, or overflow-pitch DXGI pointer shapes.
// Called by main() in rincast-streamer-tests.
void TestDesktopCaptureCursorBounds() {
    // 32x32 BGRA color cursor: pitch=128, size=4096.
    CHECK(rcs::IsValidCursorShapeBounds(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 32, 32, 128, 4096));
    CHECK(!rcs::IsValidCursorShapeBounds(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 32, 32, 128, 4095));
    CHECK(!rcs::IsValidCursorShapeBounds(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 32, 32, 124, 4096));
    CHECK(rcs::IsValidCursorShapeBounds(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MASKED_COLOR, 16, 16, 64, 1024));

    // 32x64 monochrome (32x32 AND + 32x32 XOR): pitch=4, size=256.
    CHECK(rcs::IsValidCursorShapeBounds(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME, 32, 64, 4, 256));
    CHECK(!rcs::IsValidCursorShapeBounds(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME, 32, 63, 4, 256));
    CHECK(!rcs::IsValidCursorShapeBounds(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME, 32, 64, 3, 256));
    CHECK(!rcs::IsValidCursorShapeBounds(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_MONOCHROME, 32, 64, 4, 255));

    // Reject zero/oversized dimensions and unknown shape types.
    CHECK(!rcs::IsValidCursorShapeBounds(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 0, 32, 128, 4096));
    CHECK(!rcs::IsValidCursorShapeBounds(DXGI_OUTDUPL_POINTER_SHAPE_TYPE_COLOR, 2048, 32, 8192, 262144));
    CHECK(!rcs::IsValidCursorShapeBounds(999, 32, 32, 128, 4096));
    std::printf("streamer DesktopCapture cursor-shape bounds guards: ok\n");
}

// Verifies CompileShader null guards and QuadRenderer Init/Draw boundary handling on a real D3D11 device.
// Prevents null dereferences, zero-size render-target division by zero, and NaN constant-buffer uploads.
// Called by main() in rincast-streamer-tests.
void TestGpuAndQuadRendererBounds() {
    CHECK(rcs::CompileShader(nullptr, "vs", "vs_5_0") == nullptr);
    CHECK(rcs::CompileShader("float4 ps():SV_Target{return 0;}", nullptr, "ps_5_0") == nullptr);
    CHECK(rcs::CompileShader("float4 ps():SV_Target{return 0;}", "ps", nullptr) == nullptr);

    rcs::QuadRenderer uninit;
    CHECK(!uninit.Init(nullptr));
    uninit.Draw(nullptr, nullptr, nullptr, 0, 0, 0, 0, 10, 10);

    ComPtr<ID3D11DeviceContext> ctx;
    auto dev = CreateHardwareOrWarpDevice(ctx);
    CHECK(dev != nullptr);
    if (!dev) return;

    rcs::QuadRenderer quad;
    CHECK(quad.Init(dev.Get()));

    D3D11_TEXTURE2D_DESC td{};
    td.Width = 4;
    td.Height = 4;
    td.MipLevels = td.ArraySize = td.SampleDesc.Count = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    uint32_t srcPx[16];
    for (uint32_t& p : srcPx) p = 0xFF336699u;
    D3D11_SUBRESOURCE_DATA init{srcPx, 4 * 4, 0};
    ComPtr<ID3D11Texture2D> srcTex;
    ComPtr<ID3D11ShaderResourceView> srv;
    CHECK(SUCCEEDED(dev->CreateTexture2D(&td, &init, &srcTex)));
    CHECK(SUCCEEDED(dev->CreateShaderResourceView(srcTex.Get(), nullptr, &srv)));

    td.BindFlags = D3D11_BIND_RENDER_TARGET;
    ComPtr<ID3D11Texture2D> rtTex;
    ComPtr<ID3D11RenderTargetView> rtv;
    CHECK(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &rtTex)));
    CHECK(SUCCEEDED(dev->CreateRenderTargetView(rtTex.Get(), nullptr, &rtv)));
    const float black[4] = {0, 0, 0, 1};
    ctx->ClearRenderTargetView(rtv.Get(), black);

    // Degenerate / non-finite calls must no-op safely without crashing.
    const float qnan = std::numeric_limits<float>::quiet_NaN();
    quad.Draw(ctx.Get(), srv.Get(), rtv.Get(), 0, 4, 0, 0, 4, 4);
    quad.Draw(ctx.Get(), srv.Get(), rtv.Get(), 4, 0, 0, 0, 4, 4);
    quad.Draw(ctx.Get(), srv.Get(), rtv.Get(), 4, 4, qnan, 0, 4, 4);
    quad.Draw(nullptr, srv.Get(), rtv.Get(), 4, 4, 0, 0, 4, 4);

    // Valid draw fills render target with source color.
    quad.Draw(ctx.Get(), srv.Get(), rtv.Get(), 4, 4, 0, 0, 4, 4);
    td.Usage = D3D11_USAGE_STAGING;
    td.BindFlags = 0;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ComPtr<ID3D11Texture2D> staging;
    CHECK(SUCCEEDED(dev->CreateTexture2D(&td, nullptr, &staging)));
    ctx->CopyResource(staging.Get(), rtTex.Get());
    D3D11_MAPPED_SUBRESOURCE map{};
    CHECK(SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map)));
    const auto* row = static_cast<const uint8_t*>(map.pData);
    CHECK(row[0] == 0x99 && row[1] == 0x66 && row[2] == 0x33 && row[3] == 0xFF);
    ctx->Unmap(staging.Get(), 0);
    std::printf("streamer GPU CompileShader & QuadRenderer bounds guards: ok\n");
}

// Verifies util.cpp UTF-8 conversion, Base64 null/padding guards, ReadFileBytes, and IsProcessRunning null checks.
// Prevents null-pointer dereferences, negative tellg() allocations, and empty-blob DPAPI calls.
// Called by main() in rincast-streamer-tests.
void TestUtilBoundsAndBase64() {
    CHECK(rcs::Widen("").empty());
    CHECK(rcs::Narrow(L"").empty());
    const std::string utf8 = "RinCast-\xE6\xB5\x8B\xE8\xAF\x95-123";
    CHECK(rcs::Narrow(rcs::Widen(utf8)) == utf8);

    CHECK(rcs::Base64Encode(nullptr, 16).empty());
    CHECK(rcs::Base64Encode("abc", 0).empty());
    const std::string payload = "hello\0world!";
    const std::string enc = rcs::Base64Encode(payload.data(), payload.size());
    const auto dec = rcs::Base64Decode(enc);
    CHECK(dec.size() == payload.size() && std::memcmp(dec.data(), payload.data(), payload.size()) == 0);
    CHECK(rcs::Base64Decode("!!!===").empty());
    CHECK(!rcs::UnprotectString("!!!").has_value());
    CHECK(rcs::UnprotectString("").has_value() && rcs::UnprotectString("")->empty());

    const auto emptyPath = rcs::DataDir() / "empty-probe.bin";
    CHECK(rcs::WriteFileAtomic(emptyPath, ""));
    std::vector<uint8_t> bytes = {1, 2, 3};
    CHECK(rcs::ReadFileBytes(emptyPath, bytes) && bytes.empty());
    CHECK(!rcs::ReadFileBytes(rcs::DataDir() / "nonexistent-probe.bin", bytes));

    CHECK(!rcs::IsProcessRunning(nullptr));
    CHECK(!rcs::IsProcessRunning(L""));
    std::printf("streamer util UTF-8, Base64, file & process bounds guards: ok\n");
}

// Verifies Steam library VDF path unescaping and openvrpaths external_drivers malformed-entry resilience.
// Prevents regex overhead, truncated quote bugs, and non-string entries from hiding valid SteamVR drivers.
// Called by main() in rincast-streamer-tests.
void TestSteamVrParsingGuards() {
    const std::string vdf =
        "\"libraryfolders\"\n{\n"
        "  \"0\" { \"path\" \"C:\\\\Program Files (x86)\\\\Steam\" }\n"
        "  \"1\" { \"path\"\t\"D:\\\\SteamLibrary\" }\n"
        "  \"2\" { \"path\" \"E:\\\\unterminated\n"
        "  \"3\" { \"path\" \"\" }\n"
        "}\n";
    const auto libs = rcs::steamvr::ParseSteamLibraryVdfPaths(vdf);
    CHECK(libs.size() == 2);
    CHECK(libs[0] == "C:\\Program Files (x86)\\Steam");
    CHECK(libs[1] == "D:\\SteamLibrary");

    const rcs::json paths = {
        {"external_drivers", rcs::json::array({nullptr, 42, rcs::json::object(), "", "C:\\RinCast\\driver"})},
    };
    const auto drivers = rcs::steamvr::ExtractExternalDriverPaths(paths);
    CHECK(drivers.size() == 1 && drivers[0] == "C:\\RinCast\\driver");
    CHECK(rcs::steamvr::ExtractExternalDriverPaths(rcs::json::array()).empty());
    CHECK(rcs::steamvr::ExtractExternalDriverPaths(rcs::json{{"external_drivers", nullptr}}).empty());
    std::printf("streamer SteamVR VDF & openvrpaths parsing guards: ok\n");
}

}  // namespace

void TestTextBatchingAndProducerLiveness() {
    // 1. Default desktop mode (useVirtualKeys=false): multi-line text uses KEYEVENTF_UNICODE
    //    (so CJK IMEs never hijack ASCII input) while preserving exact char -> Return -> char order and CRLF.
    {
        const auto batches = rcs::input::BuildTextInputBatches(L"ab\r\ncd", 64);
        CHECK(batches.size() == 1);
        if (batches.size() == 1) {
            const auto& b = batches[0];
            CHECK(b.size() == 10);  // a, b, Return, c, d (2 INPUTs each)
            if (b.size() == 10) {
                CHECK((b[0].ki.dwFlags & KEYEVENTF_UNICODE) != 0 && b[0].ki.wScan == L'a');
                CHECK((b[2].ki.dwFlags & KEYEVENTF_UNICODE) != 0 && b[2].ki.wScan == L'b');
                CHECK(b[4].ki.wVk == VK_RETURN && (b[4].ki.dwFlags & KEYEVENTF_KEYUP) == 0);
                CHECK(b[5].ki.wVk == VK_RETURN && (b[5].ki.dwFlags & KEYEVENTF_KEYUP) != 0);
                CHECK((b[6].ki.dwFlags & KEYEVENTF_UNICODE) != 0 && b[6].ki.wScan == L'c');
                CHECK((b[8].ki.dwFlags & KEYEVENTF_UNICODE) != 0 && b[8].ki.wScan == L'd');
            }
        }
    }
    // 1b. Secure desktop mode (useVirtualKeys=true): printable ASCII maps to real wVk + hardware wScan
    //     with atomic Shift/CapsLock inversion (guarded by layout capability so non-US locales pass),
    //     Tab maps to VK_TAB, and non-ASCII falls back to KEYEVENTF_UNICODE.
    const HKL layout = GetKeyboardLayout(0);
    const SHORT scanA = VkKeyScanExW(L'a', layout);
    const SHORT scanUpperA = VkKeyScanExW(L'A', layout);
    const SHORT scanUpperX = VkKeyScanExW(L'X', layout);
    if (scanA != -1 && HIBYTE(scanA) == 0 && scanUpperA != -1 && HIBYTE(scanUpperA) == 1) {
        const auto vkBatches = rcs::input::BuildTextInputBatches(L"A\t\u4f60", 64, true, layout, false);
        CHECK(vkBatches.size() == 1);
        if (vkBatches.size() == 1) {
            const auto& b = vkBatches[0];
            // 'A' (Shift+A = 4) + '\t' (2) + U+4F60 (2) = 8 INPUTs
            CHECK(b.size() == 8);
            if (b.size() == 8) {
                CHECK(b[0].ki.wVk == VK_LSHIFT && (b[0].ki.dwFlags & KEYEVENTF_KEYUP) == 0);
                CHECK((b[1].ki.dwFlags & KEYEVENTF_UNICODE) == 0 && b[1].ki.wVk == LOBYTE(scanUpperA));
                CHECK((b[2].ki.dwFlags & KEYEVENTF_KEYUP) != 0 && b[2].ki.wVk == LOBYTE(scanUpperA));
                CHECK(b[3].ki.wVk == VK_LSHIFT && (b[3].ki.dwFlags & KEYEVENTF_KEYUP) != 0);
                CHECK(b[4].ki.wVk == VK_TAB && (b[4].ki.dwFlags & KEYEVENTF_KEYUP) == 0);
                CHECK(b[5].ki.wVk == VK_TAB && (b[5].ki.dwFlags & KEYEVENTF_KEYUP) != 0);
                CHECK((b[6].ki.dwFlags & KEYEVENTF_UNICODE) != 0 && b[6].ki.wScan == L'\u4f60');
                CHECK((b[7].ki.dwFlags & (KEYEVENTF_UNICODE | KEYEVENTF_KEYUP)) ==
                      (KEYEVENTF_UNICODE | KEYEVENTF_KEYUP));
            }
        }
        // CapsLock ON: 'a' needs Shift, 'A' must NOT send Shift.
        const auto caps = rcs::input::BuildTextInputBatches(L"aA", 64, true, layout, true);
        CHECK(caps.size() == 1);
        if (caps.size() == 1) {
            const auto& b = caps[0];
            CHECK(b.size() == 6);  // 'a' (Shift+a = 4) + 'A' (unshifted A = 2)
            if (b.size() == 6) {
                CHECK(b[0].ki.wVk == VK_LSHIFT && (b[0].ki.dwFlags & KEYEVENTF_KEYUP) == 0);
                CHECK(b[1].ki.wVk == LOBYTE(scanA));
                CHECK(b[3].ki.wVk == VK_LSHIFT && (b[3].ki.dwFlags & KEYEVENTF_KEYUP) != 0);
                CHECK(b[4].ki.wVk == LOBYTE(scanUpperA) && (b[4].ki.dwFlags & KEYEVENTF_KEYUP) == 0);
                CHECK(b[5].ki.wVk == LOBYTE(scanUpperA) && (b[5].ki.dwFlags & KEYEVENTF_KEYUP) != 0);
            }
        }
    }
    // 2. Long text must split cleanly into <=64-INPUT batches without splitting a char's modifier pair.
    if (scanUpperX != -1 && HIBYTE(scanUpperX) == 1) {
        const std::wstring longText(100, L'X');
        const auto batches = rcs::input::BuildTextInputBatches(longText, 64, true, layout, false);
        CHECK(batches.size() == 7);  // 100 * 4 = 400 INPUTs -> 6*64 + 16
        size_t total = 0;
        for (const auto& b : batches) {
            CHECK(!b.empty() && b.size() <= 64);
            CHECK((b.size() % 4) == 0);  // Never splits Shift-down / X / Shift-up across batches
            CHECK(b.front().ki.wVk == VK_LSHIFT && (b.front().ki.dwFlags & KEYEVENTF_KEYUP) == 0);
            CHECK(b.back().ki.wVk == VK_LSHIFT && (b.back().ki.dwFlags & KEYEVENTF_KEYUP) != 0);
            total += b.size();
        }
        CHECK(total == 400);
    }
    // 3. Elevated SteamVR/game producer under asInvoker Streamer: ERROR_ACCESS_DENIED means alive (if heartbeat fresh).
    {
        constexpr int64_t kSec = 1'000'000'000LL;
        CHECK(rcs::IsProducerProcessAlive(true, ERROR_SUCCESS, WAIT_TIMEOUT, 10 * kSec, 9 * kSec));
        CHECK(!rcs::IsProducerProcessAlive(true, ERROR_SUCCESS, WAIT_OBJECT_0, 10 * kSec, 9 * kSec));
        CHECK(rcs::IsProducerProcessAlive(false, ERROR_ACCESS_DENIED, WAIT_FAILED, 10 * kSec, 9 * kSec));
        CHECK(rcs::IsProducerProcessAlive(false, ERROR_ACCESS_DENIED, WAIT_FAILED, 10 * kSec, 0));
        CHECK(!rcs::IsProducerProcessAlive(false, ERROR_ACCESS_DENIED, WAIT_FAILED, 20 * kSec, 10 * kSec));
        CHECK(!rcs::IsProducerProcessAlive(false, ERROR_INVALID_PARAMETER, WAIT_FAILED, 10 * kSec, 9 * kSec));
    }
    std::printf("streamer text input batching & elevated producer liveness: ok\n");
}

void TestVrBridgeRestartAndDriverTiming() {
    // 1. Euclidean floor NextVsyncNs must not skip a vsync when now < epoch (e.g. forward vsync shift).
    {
        constexpr int64_t kEpoch = 1'000'000'000LL;
        constexpr int64_t kPeriod = 11'111'111LL;
        CHECK(rcvr::NextVsyncNs(kEpoch - 5'000'000LL, kEpoch, kPeriod, 0) == kEpoch);
        CHECK(rcvr::NextVsyncNs(kEpoch - 1, kEpoch, kPeriod, 0) == kEpoch);
        CHECK(rcvr::NextVsyncNs(kEpoch - kPeriod, kEpoch, kPeriod, 0) == kEpoch);
        CHECK(rcvr::NextVsyncNs(kEpoch - kPeriod - 1, kEpoch, kPeriod, 0) == kEpoch - kPeriod);
        CHECK(rcvr::NextVsyncNs(kEpoch, kEpoch, kPeriod, 0) == kEpoch + kPeriod);
        CHECK(rcvr::NextVsyncNs(kEpoch + 5'000'000LL, kEpoch, kPeriod, 0) == kEpoch + kPeriod);
        CHECK(rcvr::NextVsyncNs(kEpoch - 5'000'000LL, kEpoch, kPeriod, kEpoch - 1'000'000LL) == kEpoch + kPeriod);
        CHECK(rcvr::NextVsyncNs(kEpoch, kEpoch, 0, 0) > kEpoch);
    }

    // 2. DisplayConfig validation and refresh-rate sanitization must reject NaN/Inf/zero/extreme inputs.
    {
        float fov[8] = {1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f, 1.0f};
        CHECK(rcvr::IsValidLiveDisplayConfig(1920, 1920, 90.0f, 0.063f, fov));
        CHECK(!rcvr::IsValidLiveDisplayConfig(0, 1920, 90.0f, 0.063f, fov));
        CHECK(!rcvr::IsValidLiveDisplayConfig(1920, 0, 90.0f, 0.063f, fov));
        CHECK(!rcvr::IsValidLiveDisplayConfig(1920, 1920, 0.0f, 0.063f, fov));
        CHECK(!rcvr::IsValidLiveDisplayConfig(1920, 1920, std::numeric_limits<float>::quiet_NaN(), 0.063f, fov));
        CHECK(!rcvr::IsValidLiveDisplayConfig(1920, 1920, std::numeric_limits<float>::infinity(), 0.063f, fov));
        CHECK(!rcvr::IsValidLiveDisplayConfig(1920, 1920, 90.0f, -0.1f, fov));
        fov[3] = std::numeric_limits<float>::quiet_NaN();
        CHECK(!rcvr::IsValidLiveDisplayConfig(1920, 1920, 90.0f, 0.063f, fov));
        CHECK(rcvr::SanitizeRefreshRate(0.0f, 72.0f) == 72.0f);
        CHECK(rcvr::SanitizeRefreshRate(std::numeric_limits<float>::quiet_NaN(), 90.0f) == 90.0f);
        CHECK(rcvr::VsyncPeriodNsFromHz(0.0f, 90.0f) > 0);
        CHECK(rcvr::VsyncPeriodNsFromHz(120.0f, 90.0f) == 8'333'333LL);
    }

    // 3. VrBridgeHost restart while BridgeClient holds shared memory open must preserve monotonic
    //    configGeneration (> previous) and refresh shared texture names so drivers never get stuck at 1 == 1.
    {
        const std::wstring pid = std::to_wstring(GetCurrentProcessId());
        const std::wstring shmName = L"Local\\RinCastVRBridge.RestartTest." + pid;
        const std::wstring frameEvtName = L"Local\\RinCastVRFrameReady.RestartTest." + pid;
        const std::wstring trackEvtName = L"Local\\RinCastVRTracking.RestartTest." + pid;
        const rcvr::BridgeNames names{shmName.c_str(), frameEvtName.c_str(), trackEvtName.c_str()};

        std::error_code ec;
        std::filesystem::remove(rcs::DataDir() / L"display.json", ec);

        rcvr::DisplayConfig cfg{};
        cfg.eyeWidth = 1024;
        cfg.eyeHeight = 1024;
        cfg.refreshRate = 90.0f;
        cfg.ipd = 0.063f;
        cfg.fovTan[0][0] = cfg.fovTan[0][1] = cfg.fovTan[0][2] = cfg.fovTan[0][3] = 1.0f;
        cfg.fovTan[1][0] = cfg.fovTan[1][1] = cfg.fovTan[1][2] = cfg.fovTan[1][3] = 1.0f;

        auto adapter = rcs::PreferredAdapter();
        auto driverDevice = rcs::CreateDevice(adapter.Get());
        ComPtr<ID3D11Device1> driverDev1;
        if (driverDevice) driverDevice.As(&driverDev1);

        rcvr::BridgeClient persistentDriver;
        LONG genAfterFirst = 0;
        std::wstring firstTex0;
        ComPtr<ID3D11Texture2D> heldOldTex0;
        {
            rcs::VrBridgeHost host1;
            CHECK(host1.Start(names));
            CHECK(host1.Shared()->configGeneration == 0);
            CHECK(!host1.Configure(cfg, false));  // false = no SteamVR restart required
            CHECK(persistentDriver.Open(names));
            genAfterFirst = persistentDriver.shared()->configGeneration;
            CHECK(genAfterFirst == 1);
            firstTex0 = persistentDriver.shared()->textureNames[0];
            CHECK(!firstTex0.empty());
            if (driverDev1) {
                CHECK(SUCCEEDED(driverDev1->OpenSharedResourceByName(
                    firstTex0.c_str(), DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                    IID_PPV_ARGS(&heldOldTex0))));
            }
            host1.Stop();
        }
        // persistentDriver still holds the mapping AND heldOldTex0 still holds firstTex0's NT handle open!
        {
            // Remove display.json first so Start() does not immediately auto-Configure: verify
            // Start() itself bumps configGeneration past genAfterFirst so the driver drops stale textures.
            std::filesystem::remove(rcs::DataDir() / L"display.json", ec);
            rcs::VrBridgeHost host2;
            CHECK(host2.Start(names));
            const LONG genAfterRestart = persistentDriver.shared()->configGeneration;
            CHECK(genAfterRestart > genAfterFirst);
            CHECK(persistentDriver.shared()->latestReadySlot == -1);
            CHECK(persistentDriver.shared()->textureNames[0][0] == L'\0');
            CHECK(!host2.Configure(cfg, false));
            const LONG genAfterReconfig = persistentDriver.shared()->configGeneration;
            CHECK(genAfterReconfig > genAfterRestart);
            const std::wstring secondTex0 = persistentDriver.shared()->textureNames[0];
            CHECK(!secondTex0.empty() && secondTex0 != firstTex0);
            if (driverDev1) {
                ComPtr<ID3D11Texture2D> newTex0;
                CHECK(SUCCEEDED(driverDev1->OpenSharedResourceByName(
                    secondTex0.c_str(), DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
                    IID_PPV_ARGS(&newTex0))));
            }
            host2.Stop();
        }
        heldOldTex0.Reset();
        persistentDriver.Close();
        std::filesystem::remove(rcs::DataDir() / L"display.json", ec);
    }
    std::printf("streamer vr bridge restart & driver timing: ok\n");
}

void TestServiceSessionAndCaptureReconnectPolicy() {
    // 1. Service session transition: logoff/disconnect must tear down even when activeSessionId becomes invalid.
    {
        using Action = rc_ipc::ServiceSessionAction;
        CHECK(rc_ipc::EvaluateServiceSessionTransition(false, 0xFFFFFFFFu, L"", 1u, L"S-1-5-21-1", true) ==
              Action::Teardown);
        CHECK(rc_ipc::EvaluateServiceSessionTransition(false, 0xFFFFFFFFu, L"", 1u, L"", false) == Action::Teardown);
        CHECK(rc_ipc::EvaluateServiceSessionTransition(false, 0xFFFFFFFFu, L"", 0xFFFFFFFFu, L"", false) == Action::Keep);
        CHECK(rc_ipc::EvaluateServiceSessionTransition(true, 1u, L"S-1-5-21-1", 0xFFFFFFFFu, L"", false) ==
              Action::SwitchSession);
        CHECK(rc_ipc::EvaluateServiceSessionTransition(true, 1u, L"S-1-5-21-1", 1u, L"S-1-5-21-1", true) == Action::Keep);
        CHECK(rc_ipc::EvaluateServiceSessionTransition(true, 2u, L"S-1-5-21-1", 1u, L"S-1-5-21-1", true) ==
              Action::SwitchSession);
        CHECK(rc_ipc::EvaluateServiceSessionTransition(true, 1u, L"S-1-5-21-2", 1u, L"S-1-5-21-1", true) ==
              Action::SwitchSession);
    }

    // 2. Pipe reconnect policy: immediate 0ms retry on newly discovered pipe config, bounded <= 1500ms backoff.
    {
        uint32_t backoff = 250;
        bool fastUsed = false;
        CHECK(rc_ipc::ComputePipeRetryDelayMs(backoff, false, fastUsed) == 250u && backoff == 500u);
        CHECK(rc_ipc::ComputePipeRetryDelayMs(backoff, false, fastUsed) == 500u && backoff == 1000u);
        CHECK(rc_ipc::ComputePipeRetryDelayMs(backoff, false, fastUsed) == 1000u && backoff == 1500u);
        CHECK(rc_ipc::ComputePipeRetryDelayMs(backoff, false, fastUsed) == 1500u && backoff == 1500u);
        // Rotated pipe/nonce found on disk: resets backoff and grants one 0ms fast retry, no spin afterward.
        CHECK(rc_ipc::ComputePipeRetryDelayMs(backoff, true, fastUsed) == 0u && backoff == 250u && fastUsed);
        CHECK(rc_ipc::ComputePipeRetryDelayMs(backoff, true, fastUsed) == 250u && backoff == 500u && !fastUsed);
    }

    // 3. DesktopCapture duplication desc sync updates monitor logical width/height and rotation angle.
    {
        int w = 1920, h = 1080, rot = 0;
        rc_ipc::SyncMonitorFromDuplicationDesc(w, h, rot, 1080, 1920, 2);  // DXGI_MODE_ROTATION_ROTATE90
        CHECK(w == 1080 && h == 1920 && rot == 90);
        rc_ipc::SyncMonitorFromDuplicationDesc(w, h, rot, 1080, 1920, 4);  // DXGI_MODE_ROTATION_ROTATE270
        CHECK(w == 1080 && h == 1920 && rot == 270);
        rc_ipc::SyncMonitorFromDuplicationDesc(w, h, rot, 1920, 1080, 3);  // DXGI_MODE_ROTATION_ROTATE180
        CHECK(w == 1920 && h == 1080 && rot == 180);
        rc_ipc::SyncMonitorFromDuplicationDesc(w, h, rot, 0, 0, 1);
        CHECK(w == 1920 && h == 1080 && rot == 0);
    }
    std::printf("streamer service session, pipe reconnect & desktop duplication sync policy: ok\n");
}

void TestHttpUrlAndPortMapperGatewayGuards() {
    // 1. Settings::FromJson cloudUrl enforcement requires https:// for public hosts while allowing LAN/loopback.
    auto checkCloudUrl = [](const std::string& raw) {
        rcs::Settings s;
        s.FromJson({{"cloudUrl", raw}});
        return s.cloudUrl;
    };
    CHECK(checkCloudUrl("http://localhost:8080/api") == "http://localhost:8080/api");
    CHECK(checkCloudUrl("http://127.0.0.1:3000/") == "http://127.0.0.1:3000");
    CHECK(checkCloudUrl("http://[::1]:3000") == "http://[::1]:3000");
    CHECK(checkCloudUrl("http://192.168.1.42:8080/") == "http://192.168.1.42:8080");
    CHECK(checkCloudUrl("http://10.0.0.5") == "http://10.0.0.5");
    CHECK(checkCloudUrl("http://172.16.5.9") == "http://172.16.5.9");
    CHECK(checkCloudUrl("http://rincast.com/") == "https://rincast.com");
    CHECK(checkCloudUrl("https://rincast.com/") == "https://rincast.com");
    CHECK(checkCloudUrl("http://169.254.169.254/latest") == "https://169.254.169.254/latest");
    CHECK(checkCloudUrl("bad\r\nHeader: 1") == "https://rincast.com");

    // 2. IsUpnpGatewayHttpUrl pins SSDP/UPnP requests strictly to http://<gateway-ip>.
    const uint32_t kGw = 0xC0A80101u;  // 192.168.1.1
    CHECK(rcs::IsUpnpGatewayHttpUrl("http://192.168.1.1:5000/ctl/IPConn", kGw));
    CHECK(rcs::IsUpnpGatewayHttpUrl("http://192.168.1.1/desc.xml", kGw));
    CHECK(!rcs::IsUpnpGatewayHttpUrl("https://192.168.1.1/desc.xml", kGw));
    CHECK(!rcs::IsUpnpGatewayHttpUrl("http://127.0.0.1:8080/ctl", kGw));
    CHECK(!rcs::IsUpnpGatewayHttpUrl("http://169.254.169.254/latest", kGw));
    CHECK(!rcs::IsUpnpGatewayHttpUrl("http://router.local/desc.xml", kGw));
    CHECK(!rcs::IsUpnpGatewayHttpUrl("http://user@192.168.1.1/desc.xml", kGw));
    CHECK(!rcs::IsUpnpGatewayHttpUrl("http://192.168.1.1:99999/desc.xml", kGw));
    std::printf("streamer URL HTTPS enforcement & UPnP gateway IP pinning: ok\n");
}

void TestStreamerSettingsAndAtomicWriteHardening() {
    // 1. Settings::FromJson clamps NaN/bounds and sanitizes cloudUrl.
    {
        rcs::Settings s;
        s.FromJson({
            {"vrBitrateMbps", 99999},
            {"desktopMaxHeight", 120},
            {"desktopFps", 999},
            {"cloudUrl", "http://rincast.com/"},
            {"codec", "invalid_codec"},
            {"openxrRuntime", "rogue_runtime"},
        });
        CHECK(s.vrBitrateMbps <= rc::bounds::kVrBitrateMax);
        CHECK(s.desktopMaxHeight == 480);
        CHECK(s.desktopFps == 240);
        CHECK(s.cloudUrl == "https://rincast.com");
        CHECK(s.codec == "auto");
        CHECK(s.openxrRuntime == "steamvr");
        {
            // Both noise keys present: the canonical strength wins and the legacy level follows it.
            rcs::Settings noise;
            noise.FromJson({{"micNoiseStrength", 0.9f}, {"micNoiseSuppression", 0}});
            CHECK(std::fabs(noise.micNoiseStrength - 0.9f) < 1e-4f);
            CHECK(noise.micNoiseSuppression == rc::bounds::NoiseStrengthToLegacyLevel(0.9f));
        }

        // Pre-existing NaN in float field must be normalized on sanitize/reload pass.
        s.externalEyeOffsetX = std::numeric_limits<float>::quiet_NaN();
        s.externalEyeGainX = std::numeric_limits<float>::infinity();
        s.FromJson({{"externalEyeOffsetY", -999.0}});
        CHECK(std::isfinite(s.externalEyeOffsetX));
        CHECK(std::isfinite(s.externalEyeGainX));
        CHECK(s.externalEyeOffsetY >= -20.0f && s.externalEyeOffsetY <= 20.0f);
    }

    // 2. WriteFileAtomic overwrites cleanly across concurrent writers without leaving temp debris,
    //    and fails cleanly when the parent directory does not exist.
    {
        const auto dir = rcs::DataDir() / L"atomic_test";
        std::filesystem::create_directories(dir);
        const auto target = dir / L"state.json";
        std::vector<std::thread> writers;
        for (int t = 0; t < 4; ++t) {
            writers.emplace_back([&, t]() {
                for (int i = 0; i < 20; ++i) {
                    CHECK(rcs::WriteFileAtomic(target, "{\"t\":" + std::to_string(t) + ",\"n\":" + std::to_string(i) + "}"));
                }
            });
        }
        for (auto& w : writers) w.join();
        std::vector<uint8_t> bytes;
        CHECK(rcs::ReadFileBytes(target, bytes));
        const nlohmann::json parsed = nlohmann::json::parse(bytes.begin(), bytes.end(), nullptr, false);
        CHECK(parsed.is_object() && parsed.contains("n"));
        int fileCount = 0;
        for (const auto& entry : std::filesystem::directory_iterator(dir)) {
            (void)entry;
            ++fileCount;
        }
        CHECK(fileCount == 1);
        CHECK(!rcs::WriteFileAtomic(dir / L"missing_sub" / L"state.json", "{}"));
    }
    std::printf("streamer Settings NaN/bounds/cloudUrl & WriteFileAtomic hardening: ok\n");
}

void TestVrBridgeConcurrentStressAndRecovery() {
    const std::wstring pid = std::to_wstring(GetCurrentProcessId());
    const std::wstring shmName = L"Local\\RinCastVRBridge.Stress." + pid;
    const std::wstring frameEvtName = L"Local\\RinCastVRFrameReady.Stress." + pid;
    const std::wstring trackEvtName = L"Local\\RinCastVRTracking.Stress." + pid;
    const rcvr::BridgeNames names{shmName.c_str(), frameEvtName.c_str(), trackEvtName.c_str()};

    rcs::VrBridgeHost host;
    CHECK(host.Start(names));
    rcvr::BridgeClient client;
    CHECK(client.Open(names));

    std::atomic<uint32_t> hapticsReceived{0};
    host.SetHapticHandler([&](const rcvr::HapticEvent&) { hapticsReceived.fetch_add(1, std::memory_order_relaxed); });

    rcvr::DisplayConfig cfg{};
    cfg.eyeWidth = 1024;
    cfg.eyeHeight = 1024;
    cfg.refreshRate = 90.f;
    cfg.ipd = 0.063f;
    for (int e = 0; e < 2; ++e)
        for (int k = 0; k < 4; ++k) cfg.fovTan[e][k] = 1.0f;
    host.Configure(cfg, false);

    std::atomic<bool> stop{false};
    std::atomic<uint64_t> trackingPublished{0};

    // Thread 1: High-rate tracking publish + lookup concurrency.
    std::thread trackThread([&] {
        uint64_t seq = 1;
        while (!stop.load(std::memory_order_relaxed)) {
            rcvr::TrackingSnapshot snap{};
            snap.sequence = seq;
            snap.targetDisplayPcNs = int64_t(seq) * 11'111'111LL;
            host.PublishTracking(snap, true);
            int64_t targetNs = 0;
            bool valid = false;
            CHECK(host.LookupTracking(seq, targetNs, valid));
            CHECK(valid && targetNs == snap.targetDisplayPcNs);
            trackingPublished.fetch_add(1, std::memory_order_relaxed);
            ++seq;
            if ((seq & 63u) == 0) Sleep(0);
        }
    });

    // Thread 2: Burst haptics ring writer (including ring wrap-around > kHapticsRing).
    std::thread hapticsThread([&] {
        LONG w = 0;
        while (!stop.load(std::memory_order_relaxed)) {
            auto* sh = client.shared();
            if (!sh) break;
            for (int b = 0; b < 8; ++b) {
                const uint32_t seq = uint32_t(w) + 1u;
                auto& slot = sh->haptics[uint32_t(w) % uint32_t(rcvr::kHapticsRing)];
                slot.hand = uint8_t(seq & 1u);
                slot.durationS = 0.01f;
                slot.frequency = 160.f;
                slot.amplitude = 0.5f;
                MemoryBarrier();
                slot.sequence = seq;
                MemoryBarrier();
                w = LONG(seq);
                InterlockedExchange(&sh->hapticsWrite, w);
            }
            Sleep(2);
        }
    });

    // Main thread: concurrent 8-bit/10-bit resolution toggles + vsync phase shifts.
    for (int i = 0; i < 16; ++i) {
        cfg.eyeWidth = (i & 1) ? 1280 : 1024;
        cfg.eyeHeight = (i & 1) ? 1280 : 1024;
        const bool tenBit = (i % 3) == 0;
        host.Configure(cfg, tenBit);
        host.ShiftVsync((i & 1) ? 1'500'000LL : -1'200'000LL);
        host.SlipVsync(2'000'000LL);
        const auto last = host.LastConfig();
        CHECK(last.eyeWidth == cfg.eyeWidth && last.eyeHeight == cfg.eyeHeight);
        Sleep(15);
    }

    stop.store(true, std::memory_order_relaxed);
    trackThread.join();
    hapticsThread.join();
    CHECK(trackingPublished.load() > 200);
    CHECK(hapticsReceived.load() > 10);

    // Stop -> Start restart must reset m_hasConfig cleanly so Configure() rebuilds fresh textures.
    host.Stop();
    client.Close();
    CHECK(host.Start(names));
    const uint32_t genBefore = host.TextureGeneration();
    host.Configure(cfg, true);
    CHECK(host.TextureGeneration() > genBefore);
    CHECK(host.SlotTexture(0) != nullptr);
    host.Stop();
    std::printf("streamer VrBridgeHost concurrent tracking/haptics/reconfig & restart stress (%llu tracking, %u haptics): ok\n",
                static_cast<unsigned long long>(trackingPublished.load()), hapticsReceived.load());
}

// Byte-mode named pipes may hand ReadFile fewer bytes than requested: a blocking read returns as
// soon as *any* data arrived. This stress test historically flaked under parallel gate load at the
// ack CHECK (old main.cpp:3984) where one such short read truncated a handshake/batch record, the
// loop treated it as a protocol break, and the next CHECK failed although the exchange was fine.
// The helper only completes the record - every value assertion stays byte-exact (same byte count,
// same magic/op/payload expectations); a read that needed more than one chunk prints a WARN so
// load-driven fragmentation stays visible instead of being silently swallowed.
static bool ReadPipeRecord(HANDLE pipe, void* buf, DWORD len) {
    BYTE* p = static_cast<BYTE*>(buf);
    DWORD done = 0;
    int chunks = 0;
    while (done < len) {
        DWORD got = 0;
        if (!ReadFile(pipe, p + done, len - done, &got, nullptr) || got == 0) return false;
        done += got;
        ++chunks;
    }
    if (chunks > 1) {
        std::printf("WARN named-pipe stress: %lu-byte record needed %d partial reads under load\n",
                    len, chunks);
    }
    return true;
}

void TestNamedPipeRestartRotationStress() {
    // Dynamic real Windows Named Pipe stress: 10 rapid server-restart cycles with
    // FILE_FLAG_FIRST_PIPE_INSTANCE, rotated pipe names + 16-byte nonces, PID check,
    // concurrent client IPC bursts, mid-stream drop, and fast-retry backoff policy.
    constexpr uint32_t kMagic = 0x52434348u;
    constexpr uint32_t kOpAuth = 2;
    constexpr uint32_t kOpBatch = 1;
#pragma pack(push, 1)
    struct Hs {
        uint32_t magic;
        uint32_t op;
        uint8_t nonce[16];
    };
    struct BatchHdr {
        uint32_t magic;
        uint32_t op;
        uint64_t seq;
        uint32_t count;
    };
#pragma pack(pop)

    const DWORD myPid = GetCurrentProcessId();
    uint64_t totalBatchesAcked = 0;

    for (int cycle = 0; cycle < 10; ++cycle) {
        const std::wstring pipeName =
            L"\\\\.\\pipe\\rincast-stress-" + std::to_wstring(myPid) + L"-" + std::to_wstring(cycle);
        uint8_t nonce[16]{};
        for (int i = 0; i < 16; ++i) nonce[i] = uint8_t((cycle * 29 + i * 7 + 3) & 0xFF);

        HANDLE serverPipe = CreateNamedPipeW(
            pipeName.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
            PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
            1, 65536, 65536, 0, nullptr);
        CHECK(serverPipe != INVALID_HANDLE_VALUE);
        if (serverPipe == INVALID_HANDLE_VALUE) break;

        std::atomic<bool> serverOk{false};
        std::atomic<int> serverReceived{0};
        std::thread serverThread([&] {
            if (!ConnectNamedPipe(serverPipe, nullptr) && GetLastError() != ERROR_PIPE_CONNECTED) {
                CloseHandle(serverPipe);
                return;
            }
            Hs hs{};
            if (!ReadPipeRecord(serverPipe, &hs, sizeof(hs)) ||
                hs.magic != kMagic || hs.op != kOpAuth || std::memcmp(hs.nonce, nonce, 16) != 0) {
                CloseHandle(serverPipe);
                return;
            }
            uint32_t reply = 1;
            DWORD wr = 0;
            if (!WriteFile(serverPipe, &reply, sizeof(reply), &wr, nullptr) || wr != sizeof(reply)) {
                CloseHandle(serverPipe);
                return;
            }
            // Handle 100 IPC batches, then drop connection cleanly (simulating CaptureHost restart).
            for (int b = 0; b < 100; ++b) {
                BatchHdr hdr{};
                if (!ReadPipeRecord(serverPipe, &hdr, sizeof(hdr)) ||
                    hdr.magic != kMagic || hdr.op != kOpBatch) {
                    break;
                }
                uint32_t sent = hdr.count;
                if (!WriteFile(serverPipe, &sent, sizeof(sent), &wr, nullptr) || wr != sizeof(sent)) break;
                serverReceived.fetch_add(1, std::memory_order_relaxed);
            }
            serverOk.store(serverReceived.load() == 100, std::memory_order_relaxed);
            if (serverOk.load()) FlushFileBuffers(serverPipe);
            DisconnectNamedPipe(serverPipe);
            CloseHandle(serverPipe);
        });

        HANDLE clientPipe = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                        SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
        CHECK(clientPipe != INVALID_HANDLE_VALUE);
        if (clientPipe != INVALID_HANDLE_VALUE) {
            ULONG serverPid = 0;
            CHECK(GetNamedPipeServerProcessId(clientPipe, &serverPid) && serverPid == myPid);
            Hs hs{kMagic, kOpAuth, {}};
            std::memcpy(hs.nonce, nonce, 16);
            DWORD wr = 0;
            uint32_t authReply = 0;
            CHECK(WriteFile(clientPipe, &hs, sizeof(hs), &wr, nullptr) && wr == sizeof(hs));
            CHECK(ReadPipeRecord(clientPipe, &authReply, sizeof(authReply)) && authReply == 1);
            for (int b = 0; b < 100; ++b) {
                BatchHdr hdr{kMagic, kOpBatch, uint64_t(b + 1), 4};
                uint32_t ack = 0;
                CHECK(WriteFile(clientPipe, &hdr, sizeof(hdr), &wr, nullptr) && wr == sizeof(hdr));
                CHECK(ReadPipeRecord(clientPipe, &ack, sizeof(ack)) && ack == 4);
                totalBatchesAcked++;
            }
            // Verify reconnect backoff fast-retry triggers immediately (0 ms) on rotated pipe info.
            uint32_t backoff = 1500;
            bool fastUsed = false;
            CHECK(rc_ipc::ComputePipeRetryDelayMs(backoff, true, fastUsed, 250, 1500) == 0);
            CHECK(fastUsed && backoff == 250);
            CloseHandle(clientPipe);
        }
        serverThread.join();
        CHECK(serverOk.load());
    }
    CHECK(totalBatchesAcked == 1000);
    std::printf("streamer Named Pipe 10-cycle rotation/auth/PID & 1000-batch IPC stress: ok\n");
}

void TestExtremeGpuNvencAndLeakSoak() {
    const char* stressEnv = std::getenv("RINCAST_STRESS");
    if (!stressEnv || std::strcmp(stressEnv, "1") != 0) return;

    uint64_t rng = 0xA0761D6478BD642FULL;
    auto nextRand = [&]() -> uint64_t {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        return rng;
    };

    // 1. 30,000-iteration Parser Fuzzing (Settings::FromJson, UPnP URL pinning, Steam URL guard).
    {
        for (int i = 0; i < 15000; ++i) {
            rcs::Settings s;
            nlohmann::json j = nlohmann::json::object();
            j["vrBitrateMbps"] = int64_t(nextRand() % 200000) - 50000;
            j["desktopFps"] = int64_t(nextRand() % 1000) - 200;
            j["desktopMaxHeight"] = int64_t(nextRand() % 8000) - 1000;
            j["foveaSize"] = double(int64_t(nextRand() % 2000) - 1000) / 100.0;
            j["externalEyeOffsetX"] = (i % 10 == 0) ? nlohmann::json("bad") : nlohmann::json(double(int64_t(nextRand() % 4000) - 2000));
            j["cloudUrl"] = (i % 3 == 0) ? "http://169.254.169.254/x\r\n" : "https://rincast.com/";
            s.FromJson(j);
            CHECK(s.vrBitrateMbps >= rc::bounds::kVrBitrateMin && s.vrBitrateMbps <= rc::bounds::kVrBitrateMax);
            CHECK(std::isfinite(s.foveaSize) && std::isfinite(s.externalEyeOffsetX));
        }
        static const char kChars[] = "abcdefghijklmnopqrstuvwxyz0123456789:/.-_@?=&%\\\r\n\"' ";
        for (int i = 0; i < 15000; ++i) {
            const size_t len = size_t(nextRand() % 96);
            std::string u;
            u.reserve(len + 12);
            if ((i % 4) == 0) u += "http://192.168.1.1:";
            else if ((i % 4) == 1) u += "steam://launch/";
            for (size_t k = 0; k < len; ++k) u.push_back(kChars[nextRand() % (sizeof(kChars) - 1)]);
            (void)rcs::IsUpnpGatewayHttpUrl(u, 0xC0A80101u);
            (void)rcs::IsSafeSteamLaunchUrl(u);
        }
    }

    // 2. 50-cycle Named Pipe torture (5,000 IPC batches) with strict handle-leak guard.
    {
        DWORD handlesBefore = 0;
        GetProcessHandleCount(GetCurrentProcess(), &handlesBefore);
        const DWORD myPid = GetCurrentProcessId();
        uint64_t acked = 0;
        for (int cycle = 0; cycle < 50; ++cycle) {
            const std::wstring pipeName =
                L"\\\\.\\pipe\\rincast-soak-" + std::to_wstring(myPid) + L"-" + std::to_wstring(cycle);
            HANDLE sp = CreateNamedPipeW(
                pipeName.c_str(), PIPE_ACCESS_DUPLEX | FILE_FLAG_FIRST_PIPE_INSTANCE,
                PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                1, 65536, 65536, 0, nullptr);
            CHECK(sp != INVALID_HANDLE_VALUE);
            if (sp == INVALID_HANDLE_VALUE) break;
            std::thread st([&] {
                if (ConnectNamedPipe(sp, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED) {
                    for (int b = 0; b < 100; ++b) {
                        uint64_t msg = 0;
                        DWORD got = 0, wr = 0;
                        if (!ReadFile(sp, &msg, sizeof(msg), &got, nullptr) || got != sizeof(msg)) break;
                        msg ^= 0x55AA55AAULL;
                        if (!WriteFile(sp, &msg, sizeof(msg), &wr, nullptr) || wr != sizeof(msg)) break;
                    }
                }
                FlushFileBuffers(sp);
                DisconnectNamedPipe(sp);
                CloseHandle(sp);
            });
            HANDLE cp = CreateFileW(pipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                    SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
            CHECK(cp != INVALID_HANDLE_VALUE);
            if (cp != INVALID_HANDLE_VALUE) {
                for (int b = 0; b < 100; ++b) {
                    const uint64_t req = uint64_t(cycle) * 1000u + uint64_t(b);
                    uint64_t resp = 0;
                    DWORD wr = 0, rd = 0;
                    if (WriteFile(cp, &req, sizeof(req), &wr, nullptr) && wr == sizeof(req) &&
                        ReadFile(cp, &resp, sizeof(resp), &rd, nullptr) && rd == sizeof(resp) &&
                        resp == (req ^ 0x55AA55AAULL)) {
                        acked++;
                    }
                }
                CloseHandle(cp);
            }
            st.join();
        }
        CHECK(acked == 5000);
        DWORD handlesAfter = 0;
        GetProcessHandleCount(GetCurrentProcess(), &handlesAfter);
        CHECK(int64_t(handlesAfter) - int64_t(handlesBefore) <= 4);
    }

    // 3. Real RTX GPU + Foveator + ColorConverter (NV12/P010) + NVENC 1,200-frame continuous soak
    //    across 4 full 8-bit/10-bit & resolution reconfig cycles with handle-leak guard.
    {
        ComPtr<IDXGIFactory1> factory;
        ComPtr<IDXGIAdapter1> nvAdapter;
        if (SUCCEEDED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) {
            for (UINT i = 0;; ++i) {
                ComPtr<IDXGIAdapter1> a;
                if (factory->EnumAdapters1(i, &a) == DXGI_ERROR_NOT_FOUND) break;
                DXGI_ADAPTER_DESC1 desc{};
                a->GetDesc1(&desc);
                if (desc.VendorId == 0x10DE && !(desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {
                    nvAdapter = a;
                    break;
                }
            }
        }
        if (nvAdapter) {
            ComPtr<ID3D11Device> dev;
            ComPtr<ID3D11DeviceContext> ctx;
            if (SUCCEEDED(D3D11CreateDevice(nvAdapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr, 0, nullptr, 0,
                                            D3D11_SDK_VERSION, &dev, nullptr, &ctx))) {
                DWORD handlesWarm = 0;
                size_t totalEncoded = 0;
                const uint32_t widths[4] = {1280, 1920, 1280, 1920};
                const uint32_t heights[4] = {720, 1080, 720, 1080};
                const bool tenBits[4] = {false, true, true, false};
                for (int round = 0; round < 4; ++round) {
                    if (round == 1) GetProcessHandleCount(GetCurrentProcess(), &handlesWarm);
                    const uint32_t w = widths[round], h = heights[round];
                    const bool tenBit = tenBits[round];
                    D3D11_TEXTURE2D_DESC td{};
                    td.Width = w; td.Height = h; td.MipLevels = td.ArraySize = 1;
                    td.Format = tenBit ? DXGI_FORMAT_R10G10B10A2_UNORM : DXGI_FORMAT_R8G8B8A8_UNORM;
                    td.SampleDesc.Count = 1;
                    td.Usage = D3D11_USAGE_DEFAULT;
                    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
                    std::vector<uint32_t> px(size_t(w) * h, tenBit ? 0xE0080200u : 0xFF808080u);
                    D3D11_SUBRESOURCE_DATA init{px.data(), w * 4, 0};
                    ComPtr<ID3D11Texture2D> src;
                    CHECK(SUCCEEDED(dev->CreateTexture2D(&td, &init, &src)));

                    rcs::Foveator fov;
                    const uint32_t encEyeW = rcs::Foveator::EncodedSize(w / 2, 0.45f);
                    const uint32_t encEyeH = rcs::Foveator::EncodedSize(h, 0.45f);
                    CHECK(fov.Init(dev.Get(), w / 2, h, encEyeW, encEyeH, 0.45f, tenBit));

                    rcs::ColorConverter conv;
                    CHECK(conv.Init(dev.Get(), encEyeW * 2, encEyeH, tenBit, true));

                    rcs::EncoderConfig ec;
                    ec.codec = rc::VideoCodec::HEVC;
                    ec.width = encEyeW * 2;
                    ec.height = encEyeH;
                    ec.fps = 90.f;
                    ec.bitrateKbps = 80000;
                    ec.inputFormat = tenBit ? DXGI_FORMAT_P010 : DXGI_FORMAT_NV12;
                    ec.tenBit = tenBit;
                    ec.sliceCount = 1;
                    auto enc = rcs::CreateEncoder(dev.Get(), 0x10DE, ec);
                    CHECK(enc != nullptr);
                    if (enc) {
                        const uint32_t bitrates[4] = {30000, 80000, 150000, 50000};
                        for (int f = 0; f < 300; ++f) {
                            const float sx = 0.15f + 0.35f * float(f % 10) / 10.f;
                            const float starts[2][2] = {{sx, 0.25f}, {sx, 0.25f}};
                            if (f > 0 && (f % 75) == 0) enc->SetBitrate(bitrates[(f / 75) & 3]);
                            CHECK(fov.Squeeze(ctx.Get(), src.Get(), starts));
                            CHECK(conv.Convert(ctx.Get(), fov.Output()));
                            rcs::EncodedFrame out;
                            CHECK(enc->Encode(conv.Output(), (f % 60) == 0, out));
                            CHECK(!out.data.empty());
                            totalEncoded++;
                        }
                    }
                }
                ctx->Flush();
                DWORD handlesEnd = 0;
                GetProcessHandleCount(GetCurrentProcess(), &handlesEnd);
                const int64_t gpuHandleDelta = int64_t(handlesEnd) - int64_t(handlesWarm);
                CHECK(totalEncoded == 1200);
                CHECK(gpuHandleDelta <= 24);
                std::printf("streamer EXTREME GPU/NVENC soak (1200 frames, 4 8/10-bit reconfigs, 30k fuzz, 50 pipes, gpuHandleDelta=%lld): ok\n",
                            static_cast<long long>(gpuHandleDelta));
            }
        }
    }
}

void TestCrossGpuEncoderDisplayCompatibility() {
    // 1. Multi-GPU / hybrid laptop & unsupported-codec fallback matrix (ResolveCodecForCaps).
    {
        // Hybrid laptop: dGPU had AV1 10-bit, but monitor lives on Intel UHD/Iris Xe iGPU (no AV1, no 10-bit).
        rcs::EncoderCaps igpu{};
        igpu.backend = "mf";
        igpu.h264 = true;
        igpu.hevc = true;
        igpu.av1 = false;
        igpu.hevc10 = false;
        igpu.av110 = false;
        const auto r1 = rcs::ResolveCodecForCaps(rc::VideoCodec::AV1, true, igpu, true, true);
        CHECK(r1.codec == rc::VideoCodec::HEVC && !r1.tenBit && r1.downgraded);

        // Older AMD RX 6500 XT / legacy GPU with H.264 only.
        rcs::EncoderCaps h264Only{};
        h264Only.backend = "mf";
        h264Only.h264 = true;
        const auto r2 = rcs::ResolveCodecForCaps(rc::VideoCodec::AV1, true, h264Only, true, true);
        CHECK(r2.codec == rc::VideoCodec::H264 && !r2.tenBit && r2.downgraded);

        // RTX 30 / RX 6000 (HEVC 10-bit supported, no AV1): AV1 -> HEVC keeps 10-bit.
        rcs::EncoderCaps rtx30{};
        rtx30.backend = "nvenc";
        rtx30.h264 = true;
        rtx30.hevc = true;
        rtx30.hevc10 = true;
        const auto r3 = rcs::ResolveCodecForCaps(rc::VideoCodec::AV1, true, rtx30, true, true);
        CHECK(r3.codec == rc::VideoCodec::HEVC && r3.tenBit && r3.downgraded);

        // Client without HEVC/AV1 forces H.264 8-bit even on AV1-capable dGPU.
        rcs::EncoderCaps rtx40 = rtx30;
        rtx40.av1 = true;
        rtx40.av110 = true;
        const auto r4 = rcs::ResolveCodecForCaps(rc::VideoCodec::AV1, true, rtx40, false, false);
        CHECK(r4.codec == rc::VideoCodec::H264 && !r4.tenBit && r4.downgraded);

        // Exact match reports downgraded == false.
        const auto r5 = rcs::ResolveCodecForCaps(rc::VideoCodec::AV1, true, rtx40, true, true);
        CHECK(r5.codec == rc::VideoCodec::AV1 && r5.tenBit && !r5.downgraded);
    }

    // 2. Odd/non-aligned desktop dimension alignment & capture format / rotation helpers.
    {
        CHECK(rcs::AlignEvenDimension(1366) == 1366);
        CHECK(rcs::AlignEvenDimension(1365) == 1364);
        CHECK(rcs::AlignEvenDimension(1921) == 1920);
        CHECK(rcs::AlignEvenDimension(1) == 0);
        CHECK(rcs::AlignEvenDimension(0) == 0);

        CHECK(rcs::IsSupportedDesktopCaptureFormat(DXGI_FORMAT_B8G8R8A8_UNORM));
        CHECK(rcs::IsSupportedDesktopCaptureFormat(DXGI_FORMAT_R8G8B8A8_UNORM));
        CHECK(rcs::IsSupportedDesktopCaptureFormat(DXGI_FORMAT_R10G10B10A2_UNORM));
        CHECK(rcs::IsSupportedDesktopCaptureFormat(DXGI_FORMAT_R16G16B16A16_FLOAT));
        CHECK(!rcs::IsSupportedDesktopCaptureFormat(DXGI_FORMAT_UNKNOWN));
        CHECK(!rcs::IsSupportedDesktopCaptureFormat(DXGI_FORMAT_NV12));

        // Portrait monitor (rotation 90/270, ModeDesc 1080x1920):
        // unrotated 1920x1080 -> false; already-rotated 1080x1920 -> true.
        CHECK(!rcs::IsPreRotatedDesktopFrame(90, 1080, 1920, 1920, 1080));
        CHECK(rcs::IsPreRotatedDesktopFrame(90, 1080, 1920, 1080, 1920));
        CHECK(rcs::IsPreRotatedDesktopFrame(270, 1080, 1920, 1080, 1920));
        CHECK(!rcs::IsPreRotatedDesktopFrame(0, 1920, 1080, 1920, 1080));
        CHECK(!rcs::IsPreRotatedDesktopFrame(180, 1920, 1080, 1920, 1080));
        CHECK(!rcs::IsPreRotatedDesktopFrame(90, 1080, 1080, 1080, 1080));

        // Progressive Desktop Duplication rebuild retry backoff (C1): fast 20 ms for first 3
        // transient failures, 50 ms for 4..10, 100 ms for sustained failures, always >= timeoutMs.
        CHECK(rcs::ComputeDuplicationRetryDelayMs(0, 0) == 20u);
        CHECK(rcs::ComputeDuplicationRetryDelayMs(1, 0) == 20u);
        CHECK(rcs::ComputeDuplicationRetryDelayMs(3, 16) == 20u);
        CHECK(rcs::ComputeDuplicationRetryDelayMs(3, 33) == 33u);
        CHECK(rcs::ComputeDuplicationRetryDelayMs(4, 0) == 50u);
        CHECK(rcs::ComputeDuplicationRetryDelayMs(10, 33) == 50u);
        CHECK(rcs::ComputeDuplicationRetryDelayMs(10, 60) == 60u);
        CHECK(rcs::ComputeDuplicationRetryDelayMs(11, 0) == 100u);
        CHECK(rcs::ComputeDuplicationRetryDelayMs(100, 33) == 100u);
        CHECK(rcs::ComputeDuplicationRetryDelayMs(100, 150) == 150u);
    }

    // 3. Real D3D11 HDR scRGB float -> SDR tonemap in QuadRenderer & ColorConverter + 1366x768 odd-half-width.
    ComPtr<ID3D11DeviceContext> ctx;
    auto dev = CreateHardwareOrWarpDevice(ctx);
    if (dev && ctx) {
        auto floatToHalf = [](float f) -> uint16_t {
            uint32_t x = 0;
            std::memcpy(&x, &f, sizeof(x));
            const uint32_t sign = (x >> 16) & 0x8000u;
            const int exp = int((x >> 23) & 0xFFu) - 127 + 15;
            const uint32_t mant = x & 0x007FFFFFu;
            if (exp <= 0) return uint16_t(sign);
            if (exp >= 31) return uint16_t(sign | 0x7C00u);
            return uint16_t(sign | (uint32_t(exp) << 10) | (mant >> 13));
        };

        // 4x2 scRGB float texture: col 0 = -0.5 (negative wide-gamut), col 1 = 1.0 (80 nit),
        // col 2 = 3.0 (240 nit SDR white), col 3 = 12.5 (1000 nit HDR highlight).
        const float levels[4] = {-0.5f, 1.0f, 3.0f, 12.5f};
        uint16_t pixels[4 * 2 * 4]{};
        for (int y = 0; y < 2; ++y) {
            for (int x = 0; x < 4; ++x) {
                const uint16_t h = floatToHalf(levels[x]);
                const size_t idx = size_t(y * 4 + x) * 4;
                pixels[idx + 0] = h;
                pixels[idx + 1] = h;
                pixels[idx + 2] = h;
                pixels[idx + 3] = floatToHalf(1.0f);
            }
        }
        D3D11_TEXTURE2D_DESC hd{};
        hd.Width = 4;
        hd.Height = 2;
        hd.MipLevels = 1;
        hd.ArraySize = 1;
        hd.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        hd.SampleDesc.Count = 1;
        hd.Usage = D3D11_USAGE_DEFAULT;
        hd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        D3D11_SUBRESOURCE_DATA init{pixels, 4 * 8, 0};
        ComPtr<ID3D11Texture2D> hdrTex;
        ComPtr<ID3D11ShaderResourceView> hdrSrv;
        CHECK(SUCCEEDED(dev->CreateTexture2D(&hd, &init, &hdrTex)) && hdrTex);
        CHECK(SUCCEEDED(dev->CreateShaderResourceView(hdrTex.Get(), nullptr, &hdrSrv)) && hdrSrv);

        // QuadRenderer hdrToSdr tonemap into BGRA8
        rcs::QuadRenderer quad;
        CHECK(quad.Init(dev.Get()));
        D3D11_TEXTURE2D_DESC od = hd;
        od.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
        od.BindFlags = D3D11_BIND_RENDER_TARGET;
        ComPtr<ID3D11Texture2D> outTex;
        ComPtr<ID3D11RenderTargetView> outRtv;
        CHECK(SUCCEEDED(dev->CreateTexture2D(&od, nullptr, &outTex)) && outTex);
        CHECK(SUCCEEDED(dev->CreateRenderTargetView(outTex.Get(), nullptr, &outRtv)) && outRtv);
        quad.Draw(ctx.Get(), hdrSrv.Get(), outRtv.Get(), 4, 2, 0, 0, 4, 2, rcs::QuadRenderer::Blend::Opaque, 0, 0, 0, 1,
                  1, rcs::QuadRenderer::HdrInput::ScRgbFp16);

        D3D11_TEXTURE2D_DESC sd = od;
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        CHECK(SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &staging)) && staging);
        ctx->CopyResource(staging.Get(), outTex.Get());
        D3D11_MAPPED_SUBRESOURCE map{};
        if (SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
            const auto* row = static_cast<const uint8_t*>(map.pData);
            const uint8_t b0 = row[0 * 4];
            const uint8_t b1 = row[1 * 4];
            const uint8_t b2 = row[2 * 4];
            const uint8_t b3 = row[3 * 4];
            ctx->Unmap(staging.Get(), 0);
            CHECK(b0 == 0);
            // Knee 0.8 / 0.2 shoulder (gpu.cpp ApplySdrShoulder, pq10_tonemap.h HdrNormalizeTonemapToSrgb):
            // scRGB 1.0 -> 0.9 linear -> sRGB ~0.9547 (byte 243); 3.0 -> 0.9833 -> byte 253; 12.5 -> 0.9966 -> byte 255.
            // Regression note: the old Reinhard 1/(1+x) crushed the 1.0 SDR white to 0.5 linear (~byte 187).
            const int expB1 = 243, expB2 = 253, expB3 = 255;
            CHECK(std::abs(b1 - expB1) <= 2);
            CHECK(std::abs(b2 - expB2) <= 2 && b2 > b1);
            CHECK(b3 == expB3 && b3 >= b2);
        }

        // ColorConverter HDR float -> NV12 + 1366x768 odd-half-width conversion
        rcs::ColorConverter ccHdr;
        CHECK(ccHdr.Init(dev.Get(), 4, 2, false));
        CHECK(ccHdr.Convert(ctx.Get(), hdrTex.Get()));
        D3D11_TEXTURE2D_DESC d1366 = od;
        d1366.Width = 1366;
        d1366.Height = 768;
        d1366.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        ComPtr<ID3D11Texture2D> tex1366;
        CHECK(SUCCEEDED(dev->CreateTexture2D(&d1366, nullptr, &tex1366)) && tex1366);
        rcs::ColorConverter cc1366;
        CHECK(cc1366.Init(dev.Get(), 1366, 768, false));
        CHECK(cc1366.Convert(ctx.Get(), tex1366.Get()));
    }

    // 4. Deterministic PQ10 scalar math (always runs, independent of D3D11 availability) +
    //    real D3D11 R10G10B10A2_UNORM -> QuadRenderer::HdrInput::Pq10 pixel readback.
    {
        CHECK(rcs::Pq10NitsToPq(0.0f) == 0.0f);
        CHECK(rcs::Pq10PqToNits(0.0f) == 0.0f);
        const auto zeroOut = rcs::Pq10ToSdrSrgb({0.0f, 0.0f, 0.0f}, 1.0f);
        CHECK(zeroOut.r == 0.0f && zeroOut.g == 0.0f && zeroOut.b == 0.0f);

        // Windows SDR white levels 80 / 200 / 240 nits (1.0 / 2.5 / 3.0x) all normalize to 1.0.
        // Knee 0.8 / 0.2 shoulder rolls 1.0 off to 0.9 linear (NOT the old Reinhard 0.5); OETF(0.9) ~= 0.9547 (byte 243).
        const float shoulderWhite = 0.9f;  // ApplySdrShoulder(1.0): d=0.2 -> 0.8 + 0.2*0.2/(0.2+0.2) = 0.9
        const float whiteSrgb = 1.055f * std::pow(shoulderWhite, 1.0f / 2.4f) - 0.055f;
        struct WhiteCase {
            float nits;
            float mult;
        };
        const WhiteCase whiteCases[] = {{80.0f, 1.0f}, {200.0f, 2.5f}, {240.0f, 3.0f}};
        for (const auto& wc : whiteCases) {
            const float pq = rcs::Pq10NitsToPq(wc.nits);
            CHECK(std::fabs(rcs::Pq10PqToNits(pq) - wc.nits) < 1e-2f);
            const auto s = rcs::Pq10ToSdrSrgb({pq, pq, pq}, wc.mult);
            CHECK(std::fabs(s.r - whiteSrgb) < 1e-4f && std::fabs(s.g - whiteSrgb) < 1e-4f &&
                  std::fabs(s.b - whiteSrgb) < 1e-4f);
        }

        // BT.2020 pure red at 240 nits boosts R via 2020->709 matrix and clamps negative G/B to 0.
        const float pq240 = rcs::Pq10NitsToPq(240.0f);
        const auto red2020 = rcs::Pq10ToSdrSrgb({pq240, 0.0f, 0.0f}, 3.0f);
        // Under the shoulder roll-off the BT.2020 red lands ~0.9832 (byte 251), still above the neutral
        // 240-nit white (~0.9547); G/B stay clamped to 0.
        CHECK(red2020.r > whiteSrgb && red2020.r > 0.97f && red2020.g == 0.0f && red2020.b == 0.0f);

        // 1000 / 4000 / 10000 nits remain strictly monotonic and finite below 1.0.
        const float pq1k = rcs::Pq10NitsToPq(1000.0f);
        const float pq4k = rcs::Pq10NitsToPq(4000.0f);
        const float pq10k = rcs::Pq10NitsToPq(10000.0f);
        const auto s1k = rcs::Pq10ToSdrSrgb({pq1k, pq1k, pq1k}, 3.0f);
        const auto s4k = rcs::Pq10ToSdrSrgb({pq4k, pq4k, pq4k}, 3.0f);
        const auto s10k = rcs::Pq10ToSdrSrgb({pq10k, pq10k, pq10k}, 3.0f);
        CHECK(std::isfinite(s1k.r) && std::isfinite(s4k.r) && std::isfinite(s10k.r));
        CHECK(s1k.r > whiteSrgb && s4k.r > s1k.r && s10k.r > s4k.r && s10k.r < 1.0f);

        // Negative / NaN / Inf inputs and non-finite or out-of-range white levels stay finite in [0, 1].
        const float qnan = std::numeric_limits<float>::quiet_NaN();
        const float infv = std::numeric_limits<float>::infinity();
        const float badWhites[] = {qnan, -infv, -2.0f, 0.0f, 0.5f, 100.0f, infv};
        for (float wl : badWhites) {
            const auto bad = rcs::Pq10ToSdrSrgb({-0.5f, qnan, infv}, wl);
            CHECK(std::isfinite(bad.r) && bad.r == 0.0f);
            CHECK(std::isfinite(bad.g) && bad.g == 0.0f);
            CHECK(std::isfinite(bad.b) && bad.b > 0.9f && bad.b <= 1.0f);
        }

        // Real D3D11 R10G10B10A2_UNORM -> QuadRenderer::HdrInput::Pq10 -> BGRA8 readback vs CPU reference.
        if (dev && ctx) {
            auto q10 = [](float v) -> uint32_t {
                return uint32_t(std::lround(std::clamp(v, 0.0f, 1.0f) * 1023.0f));
            };
            auto pack10 = [&](float r, float g, float b, uint32_t a2) -> uint32_t {
                return q10(r) | (q10(g) << 10) | (q10(b) << 20) | ((a2 & 3u) << 30);
            };
            const float pq80 = rcs::Pq10NitsToPq(80.0f);
            struct PqCol {
                float r, g, b;
                uint32_t a2;
            };
            const PqCol cols[6] = {
                {0.0f, 0.0f, 0.0f, 3u},    // 0 nit black
                {pq80, pq80, pq80, 3u},    // 80 nit neutral
                {pq240, pq240, pq240, 3u}, // 240 nit SDR white
                {pq1k, pq1k, pq1k, 3u},    // 1000 nit highlight
                {pq4k, pq4k, pq4k, 3u},    // 4000 nit highlight
                {pq240, 0.0f, 0.0f, 2u},   // BT.2020 pure red (boosts R, clamps neg G/B, preserves A=2/3)
            };
            uint32_t pqPixels[6 * 2]{};
            for (int y = 0; y < 2; ++y) {
                for (int x = 0; x < 6; ++x) {
                    pqPixels[y * 6 + x] = pack10(cols[x].r, cols[x].g, cols[x].b, cols[x].a2);
                }
            }
            D3D11_TEXTURE2D_DESC pd{};
            pd.Width = 6;
            pd.Height = 2;
            pd.MipLevels = pd.ArraySize = pd.SampleDesc.Count = 1;
            pd.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
            pd.Usage = D3D11_USAGE_DEFAULT;
            pd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
            D3D11_SUBRESOURCE_DATA pinit{pqPixels, 6 * 4, 0};
            ComPtr<ID3D11Texture2D> pqTex;
            ComPtr<ID3D11ShaderResourceView> pqSrv;
            CHECK(SUCCEEDED(dev->CreateTexture2D(&pd, &pinit, &pqTex)) && pqTex);
            CHECK(SUCCEEDED(dev->CreateShaderResourceView(pqTex.Get(), nullptr, &pqSrv)) && pqSrv);

            D3D11_TEXTURE2D_DESC pod = pd;
            pod.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
            pod.BindFlags = D3D11_BIND_RENDER_TARGET;
            ComPtr<ID3D11Texture2D> pqOut;
            ComPtr<ID3D11RenderTargetView> pqRtv;
            CHECK(SUCCEEDED(dev->CreateTexture2D(&pod, nullptr, &pqOut)) && pqOut);
            CHECK(SUCCEEDED(dev->CreateRenderTargetView(pqOut.Get(), nullptr, &pqRtv)) && pqRtv);

            D3D11_TEXTURE2D_DESC psd = pod;
            psd.Usage = D3D11_USAGE_STAGING;
            psd.BindFlags = 0;
            psd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
            ComPtr<ID3D11Texture2D> pqStage;
            CHECK(SUCCEEDED(dev->CreateTexture2D(&psd, nullptr, &pqStage)) && pqStage);

            rcs::QuadRenderer pqQuad;
            CHECK(pqQuad.Init(dev.Get()));
            pqQuad.Draw(ctx.Get(), pqSrv.Get(), pqRtv.Get(), 6, 2, 0, 0, 6, 2, rcs::QuadRenderer::Blend::Opaque, 0, 0,
                        0, 1, 1, rcs::QuadRenderer::HdrInput::Pq10, 3.0f);
            ctx->CopyResource(pqStage.Get(), pqOut.Get());
            D3D11_MAPPED_SUBRESOURCE pmap{};
            CHECK(SUCCEEDED(ctx->Map(pqStage.Get(), 0, D3D11_MAP_READ, 0, &pmap)) && pmap.pData);
            if (pmap.pData) {
                const auto* base = static_cast<const uint8_t*>(pmap.pData);
                for (int y = 0; y < 2; ++y) {
                    const uint8_t* row = base + size_t(y) * pmap.RowPitch;
                    for (int x = 0; x < 6; ++x) {
                        const rcs::Pq10Rgb qIn{float(q10(cols[x].r)) / 1023.0f, float(q10(cols[x].g)) / 1023.0f,
                                               float(q10(cols[x].b)) / 1023.0f};
                        const auto exp = rcs::Pq10ToSdrSrgb(qIn, 3.0f);
                        const int expB = int(std::lround(exp.b * 255.0f));
                        const int expG = int(std::lround(exp.g * 255.0f));
                        const int expR = int(std::lround(exp.r * 255.0f));
                        const int expA = int(std::lround((float(cols[x].a2) / 3.0f) * 255.0f));
                        CHECK(std::abs(int(row[x * 4 + 0]) - expB) <= 1);
                        CHECK(std::abs(int(row[x * 4 + 1]) - expG) <= 1);
                        CHECK(std::abs(int(row[x * 4 + 2]) - expR) <= 1);
                        CHECK(std::abs(int(row[x * 4 + 3]) - expA) <= 1);
                    }
                    // Monotonicity across 0 < 80 < 240 < 1000 < 4000 nits and BT.2020 red boost over neutral 240 nit.
                    CHECK(row[0 * 4 + 2] == 0);
                    CHECK(row[1 * 4 + 2] < row[2 * 4 + 2] && row[2 * 4 + 2] < row[3 * 4 + 2] &&
                          row[3 * 4 + 2] < row[4 * 4 + 2]);
                    // Shoulder roll-off leaves the BT.2020 red ~8 bytes above the neutral 240-nit white (251 vs 243);
                    // the +4 margin keeps a real-boost check while allowing the shader readback ±1 tolerance.
                    CHECK(row[5 * 4 + 2] > row[2 * 4 + 2] + 4 && row[5 * 4 + 1] == 0 && row[5 * 4 + 0] == 0);
                }
                ctx->Unmap(pqStage.Get(), 0);
            }
        }
    }
    std::printf("streamer cross-GPU/encoder/HDR/display compatibility regressions: ok\n");
}

void TestNetworkOptDefaults() {
    // Pure helpers behind the two default-on network knobs (video_sender.h).
    CHECK(rcs::JointFecEncoderBudgetKbps(0, 12) == 0);
    CHECK(rcs::JointFecEncoderBudgetKbps(100'000, 0) == 100'000);
    CHECK(rcs::JointFecEncoderBudgetKbps(100'000, 5) == 95'238);   // group 20 -> /1.05
    CHECK(rcs::JointFecEncoderBudgetKbps(100'000, 12) == 88'889);  // group 8  -> /1.125
    CHECK(rcs::JointFecEncoderBudgetKbps(1'000, 12) == 1'000);     // 1 Mbps floor
    CHECK(rcs::QueuePacingScale(-1.0, 5.0) == 1.0);                // no telemetry
    CHECK(rcs::QueuePacingScale(std::numeric_limits<double>::quiet_NaN(), 5.0) == 1.0);
    CHECK(rcs::QueuePacingScale(8.0, 4.0) == 1.0);                 // floor + 4 ms: no trim yet
    CHECK(std::fabs(rcs::QueuePacingScale(11.5, 4.0) - (1.0 - 0.08 * ((11.5 - 4.0 - 4.0) / 11.0))) < 1e-12);
    CHECK(std::fabs(rcs::QueuePacingScale(30.0, 4.0) - 0.92) < 1e-12);   // capped at -8%
    CHECK(std::fabs(rcs::QueuePacingScale(19.0, -1.0) - 0.92) < 1e-12);  // unknown floor -> 0 ms

    // Constructor env plumbing: unset => both knobs on, "0" => off. Every override is scoped
    // so the result does not depend on the process environment and leaks nothing to neighbors.
    SenderLoopbackPair loop;
    CHECK(loop.Open());
    loop.Start();
    {
        ScopedEnv fecUnset("RINCAST_FEC_JOINT_BUDGET", "");
        ScopedEnv pacingUnset("RINCAST_QUEUE_PACING", "");
        rcs::VideoSender dflt(loop.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000,
                              /*fecPercent=*/5, /*adaptive=*/false);
        CHECK(dflt.CurrentFecPercent() == 5);
        CHECK(dflt.TargetBitrateKbps() == 95'238);  // 100 Mbps wire budget / 1.05 at 5% FEC
    }
    {
        ScopedEnv fecOff("RINCAST_FEC_JOINT_BUDGET", "0");
        rcs::VideoSender off(loop.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000,
                             /*fecPercent=*/5, /*adaptive=*/false);
        CHECK(off.TargetBitrateKbps() == 100'000);
    }

    // Closed loop under the unset (= on) environment: Send() must bill the burst token bucket
    // at the queue-trimmed pacing rate, on top of the joint-FEC-reduced target, and the "0"
    // opt-out must skip the trim. The bucket publishes the next-frame clock, so the backlog
    // read right after Send exposes the pacing rate Send() actually handed the packetizer.
    const size_t maxHdr = std::max(sizeof(rc::VideoFragmentHeader), sizeof(rc::VideoParityHeader));
    rc::VrFrameMetadata meta{};
    const size_t fragPayload = loop.sendConn->MaxPayload() - maxHdr;
    constexpr size_t kProbeFrags = 5;
    const size_t probeTotal = kProbeFrags * fragPayload;
    rcs::EncodedFrame probe{};
    probe.keyframe = true;
    probe.timestamp = 1;
    probe.data.assign(probeTotal - 2 - sizeof(meta), 0x5A);
    const uint32_t probeMaxKbps = 2'000;
    constexpr int64_t kSimT0Ns = 1'000'000'000LL;
    constexpr int64_t kSimStepNs = 100'000'000LL;

    // Feedback sequence: a 2 ms floor first, then 25 ms and 40 ms queue samples. The EMA
    // lands at 22.72 ms against a 2.02 ms floor: 20.7 ms excess stays under Balanced's dip
    // line (max(45 + 12, floor + 25) = 57 ms) so the guard holds the target, and is past
    // floor + 15 ms so QueuePacingScale is pinned at its 0.92 cap.
    auto runProbe = [&](rcs::VideoSender& sender, int64_t& backlogNs, int64_t& elapsedNs) {
        sender.SetPacingMode(3, 20'000'000LL);
        rc::VideoFeedbackPayload fb{};
        fb.streamId = rc::kVrStreamId;
        fb.fragmentsReceived = 100;
        fb.queueDelayMs = 2.0f;
        sender.OnFeedback(fb, kSimT0Ns);
        fb.queueDelayMs = 25.0f;
        sender.OnFeedback(fb, kSimT0Ns + kSimStepNs);
        fb.queueDelayMs = 40.0f;
        sender.OnFeedback(fb, kSimT0Ns + 2 * kSimStepNs);
        const int64_t sendStartNs = rc::NowNs();
        const bool sent = sender.Send(probe, &meta, sizeof(meta), 0, 0.5, false);
        backlogNs = sender.SendBacklogNs();
        elapsedNs = rc::NowNs() - sendStartNs;
        CHECK(sent);
    };
    auto expectedDebtNs = [&](uint32_t pacingKbps) {
        const double nsPerByte = 8e6 / double(pacingKbps);
        return std::min<int64_t>(int64_t(double(rcs::FrameWireBytes(fragPayload, probeTotal, 5)) * nsPerByte),
                                 40'000'000LL);
    };

    // Scheduling preemption between Send() and the backlog read shrinks the published
    // backlog and grows elapsed by the same amount. The trimmed-vs-untrimmed bill gap is
    // only ~2 ms, so retry on a fresh sender until a sample lands with a small elapsed
    // time; with a clean sample the trimmed bill is provably above the untrimmed one.
    constexpr int64_t kCleanProbeNs = 500'000;
    constexpr int kMaxProbeAttempts = 8;
    int64_t backlogOn = 0, elapsedOn = 0;
    uint32_t trimmedKbps = 0, untrimmedKbps = 0;
    for (int attempt = 0; attempt < kMaxProbeAttempts; ++attempt) {
        ScopedEnv fecUnset("RINCAST_FEC_JOINT_BUDGET", "");
        ScopedEnv pacingUnset("RINCAST_QUEUE_PACING", "");
        rcs::VideoSender on(loop.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, probeMaxKbps,
                            /*fecPercent=*/5, /*adaptive=*/false);
        CHECK(on.CurrentFecPercent() == 5);
        CHECK(on.TargetBitrateKbps() == rcs::JointFecEncoderBudgetKbps(probeMaxKbps, 5));
        // Snapshot the pre-send pacing inputs: WireCeiling updates m_wireCapKbps from the probe frame.
        const uint32_t preTargetKbps = on.TargetBitrateKbps();
        const int preFecPercent = on.CurrentFecPercent();
        runProbe(on, backlogOn, elapsedOn);

        const double ema1 = rcs::UpdateQueueEmaMs(2.0, 25.0, 0.1);
        const double ema2 = rcs::UpdateQueueEmaMs(ema1, 40.0, 0.1);
        const double floor1 = rcs::StepQueueBaselineMs(2.0, ema1, 0.1);
        const double floor2 = rcs::StepQueueBaselineMs(floor1, ema2, 0.1);
        const double scale = rcs::QueuePacingScale(ema2, floor2);
        CHECK(std::fabs(on.Stats().queueMs - ema2) < 1e-9);
        CHECK(std::fabs(scale - 0.92) < 1e-12);
        const uint32_t paceBase = rcs::PaceBaseKbps(3, probeMaxKbps, preTargetKbps);
        // measuredOverhead is still 1.0 here: no frame had been billed by the wire ceiling yet.
        untrimmedKbps = rcs::PaceWireRateKbps(paceBase, preFecPercent, 1.0);
        trimmedKbps = std::max<uint32_t>(1000u, uint32_t(double(untrimmedKbps) * scale + 0.5));
        if (elapsedOn <= kCleanProbeNs) break;
    }
    const int64_t trimmedDebtNs = expectedDebtNs(trimmedKbps);
    const int64_t untrimmedDebtNs = expectedDebtNs(untrimmedKbps);
    CHECK(trimmedKbps < untrimmedKbps);
    CHECK(trimmedDebtNs > untrimmedDebtNs + 1'500'000LL);  // fixture: the trim moves the bill by > 1.5 ms
    CHECK(elapsedOn <= kCleanProbeNs);                          // clean sample: no preemption hid the trim gap
    CHECK(backlogOn > 0);
    CHECK(backlogOn > untrimmedDebtNs);                         // trimmed bill, not the untrimmed one
    CHECK(backlogOn <= trimmedDebtNs);                          // never more than the trimmed bill
    CHECK(backlogOn + elapsedOn >= trimmedDebtNs - 100'000LL);  // the clock was anchored from that bill

    int64_t backlogOff = 0, elapsedOff = 0;
    {
        ScopedEnv fecUnset("RINCAST_FEC_JOINT_BUDGET", "");
        ScopedEnv pacingOff("RINCAST_QUEUE_PACING", "0");
        rcs::VideoSender off(loop.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, probeMaxKbps,
                             /*fecPercent=*/5, /*adaptive=*/false);
        // The FEC knob is still on; only the queue trim is opted out.
        CHECK(off.TargetBitrateKbps() == rcs::JointFecEncoderBudgetKbps(probeMaxKbps, 5));
        runProbe(off, backlogOff, elapsedOff);
    }
    CHECK(backlogOff > 0);
    CHECK(backlogOff <= untrimmedDebtNs);
    CHECK(backlogOff + elapsedOff >= untrimmedDebtNs - 100'000LL);
    CHECK(backlogOn > backlogOff);

    loop.Stop();
    std::printf("network opt defaults (joint FEC budget, queue pacing): ok\n");
}

void TestRecoveryEpisodeDedup() {
    // P1-1: "requestKeyframe" retries that land after BeginFrame() consumed the first request
    // and before Send() commits that recovery frame are the SAME episode. The armed timestamp
    // must keep blocking repeats so one loss cannot arm a second recovery frame or feed the
    // guard again (which used to produce back-to-back recovery frames).
    SenderLoopbackPair loop;
    CHECK(loop.Open());
    loop.Start();

    MockEncoder enc;
    rcs::EncoderConfig ec{};
    ec.bitrateKbps = 100'000;
    CHECK(enc.Init(nullptr, ec));
    enc.allowInvalidate = true;

    rcs::VideoSender sender(loop.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000,
                            /*fecPercent=*/5, /*adaptive=*/false);
    sender.SetPacingMode(1, 0);
    rc::VrFrameMetadata meta{};

    auto pushFrame = [&](bool expectKeyframe, bool expectRecovery) {
        const bool kf = sender.BeginFrame(enc);
        CHECK(kf == expectKeyframe);
        rcs::EncodedFrame ef{};
        CHECK(enc.Encode(nullptr, kf, ef));
        const bool rec = sender.TakeRecovery();
        CHECK(rec == expectRecovery);
        CHECK(sender.Send(ef, &meta, sizeof(meta), 0, 1.0, rec));
    };
    pushFrame(true, false);   // frame 1: startup keyframe
    pushFrame(false, false);  // frame 2: normal

    const int64_t simNow = rc::NowNs();
    rc::VideoFeedbackPayload lossFb{};
    lossFb.streamId = rc::kVrStreamId;
    lossFb.requestKeyframe = 1;
    lossFb.framesLost = 1;
    lossFb.fragmentsReceived = 100;
    lossFb.fragmentsLost = 1;
    lossFb.lastCompleteFrame = 2;
    lossFb.lastGoodFrame = 1;
    lossFb.queueDelayMs = 2.0f;

    sender.OnFeedback(lossFb, simNow);
    CHECK(sender.WantsFrame() == true);
    // Frame 3: BeginFrame consumes the pending request and marks the frame as recovery.
    CHECK(sender.BeginFrame(enc) == false);
    CHECK(sender.TakeRecovery() == true);
    // Two retries of the same request arrive while frame 3 is still being encoded.
    sender.OnFeedback(lossFb, simNow + 5'000'000LL);
    sender.OnFeedback(lossFb, simNow + 10'000'000LL);
    rcs::EncodedFrame ef3{};
    CHECK(enc.Encode(nullptr, false, ef3));
    CHECK(sender.Send(ef3, &meta, sizeof(meta), 0, 1.0, true));

    // No second episode was armed: the next frame is neither requested nor a recovery frame.
    CHECK(sender.WantsFrame() == false);
    CHECK(sender.BeginFrame(enc) == false);
    CHECK(sender.TakeRecovery() == false);
    rcs::EncodedFrame ef4{};
    CHECK(enc.Encode(nullptr, false, ef4));
    CHECK(sender.Send(ef4, &meta, sizeof(meta), 0, 1.0, false));

    CHECK(enc.invalidatedTimestamps.size() == 1);  // one loss episode, one invalidate
    CHECK(loop.WaitForAll(loop.sendConn->Stats().packetsSent, 4, 1500));
    {
        std::lock_guard lock(loop.mutex);
        CHECK(loop.frames.size() == 4);
        if (loop.frames.size() == 4) {
            CHECK((loop.frames[0].flags & rc::kVideoKeyframe) != 0);
            CHECK((loop.frames[2].flags & rc::kVideoRecovery) != 0);
            CHECK((loop.frames[3].flags & rc::kVideoRecovery) == 0);
        }
    }
    loop.Stop();
    std::printf("recovery episode dedup (armed between BeginFrame and Send): ok\n");
}

void TestLatencyQualityAuditRegressions() {
    // 1. Adaptive FEC must still escalate on fragment loss and decay when queueDelayMs < 0.
    {
        SenderLoopbackPair loop;
        CHECK(loop.Open());
        loop.Start();
        rcs::VideoSender sender(loop.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000,
                                /*fecPercent=*/0, /*adaptive=*/true);
        sender.SetPacingMode(1, 0);
        CHECK(sender.CurrentFecPercent() == 5);  // startup guard
        int64_t simNow = rc::NowNs();
        auto sendNoQueueFb = [&](uint32_t rxFrags, uint32_t lostFrags, int64_t dtNs = 100'000'000LL) {
            simNow += dtNs;
            rc::VideoFeedbackPayload fb{};
            fb.streamId = rc::kVrStreamId;
            fb.queueDelayMs = -1.0f;  // headset without delay telemetry / pre-clock-sync
            fb.fragmentsReceived = rxFrags;
            fb.fragmentsLost = lostFrags;
            sender.OnFeedback(fb, simNow);
        };
        sendNoQueueFb(94, 6);
        CHECK(sender.CurrentFecPercent() == 8);
        sendNoQueueFb(75, 25);
        CHECK(sender.CurrentFecPercent() == 12);
        // Clean traffic without queueDelayMs still steps down after hold + quiet window.
        for (int i = 0; i < 160; ++i) sendNoQueueFb(100, 0);
        CHECK(sender.CurrentFecPercent() == 8);
        for (int i = 0; i < 60; ++i) sendNoQueueFb(100, 0);
        CHECK(sender.CurrentFecPercent() == 5);
        // 5 -> 0 is not one step: the 2% rung stays as a cheap guard until the path has proven
        // itself idle (no loss AND no fragment the parity reassembled), so reaching the user's
        // floor (basePercent=0 here) costs one more step interval.
        for (int i = 0; i < 60; ++i) sendNoQueueFb(100, 0);
        CHECK(sender.CurrentFecPercent() == 2);
        for (int i = 0; i < 60; ++i) sendNoQueueFb(100, 0);
        CHECK(sender.CurrentFecPercent() == 0);
    }

    // 2. Foveator + ColorConverter on HDR R16G16B16A16_FLOAT must tonemap + sRGB-encode
    // (matching direct ColorConverter) rather than clipping/crushing linear light into UNORM.
    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_WARP, nullptr, 0, nullptr, 0,
                                    D3D11_SDK_VERSION, &dev, nullptr, &ctx)) && dev && ctx) {
        constexpr uint32_t kEyeW = 64, kEyeH = 64;
        D3D11_TEXTURE2D_DESC td{};
        td.Width = kEyeW * 2;
        td.Height = kEyeH;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_DEFAULT;
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
        // Float16(0.2) = 0x3266 -> SDR-preserving shoulder (0.2 < knee 0.8) + sRGB ~= 0.4845 -> BT.709 limited Y ~= 122 (+dither 121-123; linear would be ~60).
        std::vector<uint16_t> hdrPixels(size_t(td.Width) * td.Height * 4, 0x3266);
        D3D11_SUBRESOURCE_DATA init{hdrPixels.data(), td.Width * 8, 0};
        ComPtr<ID3D11Texture2D> hdrTex;
        CHECK(SUCCEEDED(dev->CreateTexture2D(&td, &init, &hdrTex)) && hdrTex);

        rcs::Foveator fov;
        rcs::ColorConverter ccFov;
        const float start[2][2] = {{0.2f, 0.2f}, {0.2f, 0.2f}};
        CHECK(fov.Init(dev.Get(), kEyeW, kEyeH, kEyeW, kEyeH, 0.5f, false));
        CHECK(ccFov.Init(dev.Get(), kEyeW * 2, kEyeH, false, true));
        CHECK(fov.Squeeze(ctx.Get(), hdrTex.Get(), start));
        CHECK(ccFov.Convert(ctx.Get(), fov.Output()));

        D3D11_TEXTURE2D_DESC sd{};
        ccFov.Output()->GetDesc(&sd);
        sd.Usage = D3D11_USAGE_STAGING;
        sd.BindFlags = 0;
        sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        ComPtr<ID3D11Texture2D> staging;
        CHECK(SUCCEEDED(dev->CreateTexture2D(&sd, nullptr, &staging)) && staging);
        ctx->CopyResource(staging.Get(), ccFov.Output());
        D3D11_MAPPED_SUBRESOURCE map{};
        if (SUCCEEDED(ctx->Map(staging.Get(), 0, D3D11_MAP_READ, 0, &map))) {
            const auto* row = static_cast<const uint8_t*>(map.pData) + (kEyeH / 2) * map.RowPitch;
            const uint8_t yLeft = row[kEyeW / 2];
            const uint8_t yRight = row[kEyeW + kEyeW / 2];
            ctx->Unmap(staging.Get(), 0);
            CHECK(yLeft >= 115 && yLeft <= 125);
            CHECK(yRight >= 115 && yRight <= 125);
        }
    }
    std::printf("streamer latency/quality audit regressions (no-queue FEC, HDR foveator): ok\n");
}

// The Audio page's level meters: a lock-free peak between the audio threads and the reader,
// and the needle that holds a top for a moment and then falls at a steady pace.
void TestAudioLevelMeter() {
    using rcs::audio::MeterNeedle;
    using rcs::audio::PeakAccumulator;

    // The peak keeps the loudest sample and starts over after a take.
    PeakAccumulator peak;
    CHECK(peak.Take() == 0.f);
    peak.Push(0.25f);
    peak.Push(0.5f);
    peak.Push(0.3f);
    CHECK(std::fabs(peak.Take() - 0.5f) < 1e-6f);
    CHECK(peak.Take() == 0.f);
    // Silence, negatives and NaN raise nothing; a reset empties it.
    peak.Push(0.f);
    peak.Push(-1.f);
    peak.Push(std::numeric_limits<float>::quiet_NaN());
    CHECK(peak.Take() == 0.f);
    peak.Push(1.f);
    peak.Reset();
    CHECK(peak.Take() == 0.f);

    // A reader racing the audio thread always reads a real peak: never negative, never above
    // full scale, and not always empty while samples are flowing.
    {
        PeakAccumulator shared;
        std::atomic<bool> done{false};
        std::thread audioThread([&] {
            for (int i = 1; i <= 200000; ++i) shared.Push(float(i % 1000) / 1000.f);
            done.store(true, std::memory_order_release);
        });
        int raised = 0;
        bool inRange = true;
        while (!done.load(std::memory_order_acquire)) {
            const float taken = shared.Take();
            inRange = inRange && taken >= 0.f && taken <= 1.f;
            if (taken > 0.f) ++raised;
        }
        audioThread.join();
        CHECK(inRange);
        CHECK(raised > 0);
    }

    // Read-outs arrive 20 times a second.
    const float kStepNs = 50'000'000.f;
    // Silence reads empty; a full-scale sample reads full.
    MeterNeedle needle;
    CHECK(needle.Step(0.f, kStepNs) == 0.f);
    CHECK(std::fabs(needle.Step(1.f, kStepNs) - 1.f) < 1e-6f);
    // Half scale is about -6 dB: nine tenths of a meter that reaches down to -60 dB.
    MeterNeedle half;
    const float atHalf = half.Step(0.5f, kStepNs);
    CHECK(atHalf > 0.89f && atHalf < 0.91f);
    // A top stays for 100 ms, whatever arrives after it...
    CHECK(half.Step(0.f, kStepNs) == atHalf);
    CHECK(half.Step(0.f, kStepNs) == atHalf);
    // ...then falls 24 dB a second: 1.2 dB a read-out, 2% of the meter. A quieter sample
    // does not slow that.
    const float fallen = half.Step(0.f, kStepNs);
    CHECK(std::fabs((atHalf - fallen) - 0.02f) < 1e-4f);
    CHECK(std::fabs(half.Step(0.1f, kStepNs) - (fallen - 0.02f)) < 1e-4f);
    // The same loud sample brings it straight back and starts the hold over.
    CHECK(half.Step(0.5f, kStepNs) == atHalf);
    CHECK(half.Step(0.f, kStepNs) == atHalf);
    // A long gap counts as at most a second, so the needle never jumps down in one step.
    MeterNeedle gap;
    CHECK(gap.Step(1.f, kStepNs) == 1.f);
    CHECK(gap.Step(0.f, 3.6e12f) == 1.f);
    CHECK(std::fabs(gap.Step(0.f, 3.6e12f) - (1.f - 24.f / 60.f)) < 1e-5f);
    // Silence brings it to the floor, where it stays; a loud sample lifts it at once.
    for (int i = 0; i < 200; ++i) needle.Step(0.f, kStepNs);
    CHECK(needle.Step(0.f, kStepNs) == 0.f);
    CHECK(needle.Step(1.f, kStepNs) == 1.f);
    // A NaN peak or a NaN gap never reaches the bar.
    const float poisoned = needle.Step(std::numeric_limits<float>::quiet_NaN(),
                                       std::numeric_limits<float>::quiet_NaN());
    CHECK(std::isfinite(poisoned) && poisoned == 1.f);
    CHECK(std::isfinite(needle.Step(0.5f, std::numeric_limits<float>::quiet_NaN())));
    // A peak above full scale reads as full, never above the top of the meter.
    MeterNeedle overloaded;
    CHECK(overloaded.Step(1.5f, kStepNs) == 1.f);

    // The ten-second line's level: the loudest sample of a block and how many were at full scale.
    {
        using rcs::audio::BlockLevel;
        using rcs::audio::LevelWindow;
        uint64_t atFullScale = 123;
        // Silence reads empty, with nothing at full scale...
        const int16_t silence[4] = {0, 0, 0, 0};
        CHECK(BlockLevel(silence, 4, atFullScale) == 0.f);
        CHECK(atFullScale == 0);
        // ...half scale reads half, which is -6.0 dB; a quieter sample beside it changes nothing.
        const int16_t halfScale[3] = {16384, -8192, 0};
        const float half = BlockLevel(halfScale, 3, atFullScale);
        CHECK(std::fabs(half - 0.5f) < 1e-6f);
        CHECK(atFullScale == 0);
        CHECK(rcs::audio::PeakDbText(half) == "-6.0");
        // The ceiling is 32767 on either side of zero, and -32768 reads as the top.
        const int16_t loud[4] = {32767, -32768, 5, -32767};
        CHECK(std::fabs(BlockLevel(loud, 4, atFullScale) - 1.f) < 1e-6f);
        CHECK(atFullScale == 3);
        CHECK(rcs::audio::PeakDbText(1.f) == "0.0");
        CHECK(rcs::audio::PeakDbText(0.9999f) == "0.0");  // a hair below full scale: no "-0.0"
        CHECK(rcs::audio::PeakDbText(0.f) == "-inf");
        CHECK(rcs::audio::PeakDbText(std::numeric_limits<float>::quiet_NaN()) == "-inf");
        // A window keeps its loudest block and adds up the ceiling counts; a NaN block adds its
        // count and no peak; a reset empties it.
        LevelWindow window;
        CHECK(window.PeakDbText() == "-inf" && window.AtCeiling() == 0);
        window.Add(0.25f, 0);
        window.Add(0.5f, 2);
        window.Add(0.3f, 3);
        window.Add(std::numeric_limits<float>::quiet_NaN(), 1);
        CHECK(std::fabs(window.Peak() - 0.5f) < 1e-6f);
        CHECK(window.AtCeiling() == 6);
        CHECK(window.PeakDbText() == "-6.0");
        window.Reset();
        CHECK(window.Peak() == 0.f && window.AtCeiling() == 0 && window.PeakDbText() == "-inf");
    }
    std::printf("audio level meter (peak, hold, fall, ten-second level): ok\n");
}

// The headset's keyboard shows the input method of the window in front: what a layout and its
// answer mean, which keys switch it over, and what the watcher passes on.
void TestImeState() {
    using rcs::input::ClassifyIme;
    using rcs::input::ImeBlindness;
    using rcs::input::ImeLabel;
    using rcs::input::ImeMode;
    using rcs::input::ImeReading;
    using rcs::input::ImeState;
    using rcs::input::ImeToggleKeys;
    using rcs::input::ImeToggleLabel;
    using rcs::input::Describe;
    using rcs::input::kErrorAccessDenied;
    using rcs::input::kErrorTimeout;
    using rcs::input::WhyImeUnknown;
    using Keys = std::vector<uint16_t>;

    // A layout without an input method types letters as pressed, asked or not.
    const ImeState english = ClassifyIme(0x0409, false, 0);
    CHECK(english.mode == ImeMode::Alphanumeric && english.lang.empty());
    CHECK(std::string(english.ModeName()) == "alphanumeric");
    // Chinese, with the input method writing its own script...
    const ImeState zh = ClassifyIme(0x0804, true, rcs::input::kImeNativeMode);
    CHECK(zh.mode == ImeMode::Native && zh.lang == "zh");
    // ...and switched to letters: the same layout, a different mode.
    const ImeState zhLetters = ClassifyIme(0x0804, true, 0);
    CHECK(zhLetters.mode == ImeMode::Alphanumeric && zhLetters.lang == "zh");
    CHECK(!(zh == zhLetters));
    // Of an answer only the native flag says "own script"; the rest are shape and punctuation.
    CHECK(ClassifyIme(0x0804, true, 0x0400).mode == ImeMode::Alphanumeric);
    CHECK(ClassifyIme(0x0804, true, 0x0409).mode == ImeMode::Native);
    // A window that may not be asked (it runs as administrator) is unknown, never "letters".
    const ImeState refused = ClassifyIme(0x0804, false, 0);
    CHECK(refused.mode == ImeMode::Unknown && refused.lang == "zh");
    CHECK(std::string(refused.ModeName()) == "unknown");
    // Every layout of a language, by its language part alone.
    CHECK(ClassifyIme(0x0C04, true, 1).lang == "zh");
    CHECK(ClassifyIme(0x1004, true, 1).lang == "zh");
    CHECK(ClassifyIme(0x0411, true, 1).lang == "ja");
    CHECK(ClassifyIme(0x0412, true, 1).lang == "ko");
    CHECK(ClassifyIme(0, true, 1).mode == ImeMode::Alphanumeric);

    // Which keys switch it over: Shift for Chinese, Hangul for Korean, the next input method
    // for the rest.
    CHECK(ImeToggleKeys(0x0804) == Keys{0x10});
    CHECK(ImeToggleKeys(0x0412) == Keys{0x15});
    CHECK(ImeToggleKeys(0x0411) == Keys({0x5B, 0x20}));
    CHECK(ImeToggleKeys(0x0409) == Keys({0x5B, 0x20}));

    // The log names those keys, and names a state by its language and mode.
    CHECK(ImeToggleLabel(0x0804) == "Shift");
    CHECK(ImeToggleLabel(0x0412) == "Hangul");
    CHECK(ImeToggleLabel(0x0411) == "Win+Space");
    CHECK(ImeLabel(zh) == "zh native");
    CHECK(ImeLabel(zhLetters) == "zh alphanumeric");
    CHECK(ImeLabel(english) == "alphanumeric");
    // And it says why a window could not be read: one cause for each way the question fails.
    ImeReading reading;
    reading.langId = 0x0804;
    CHECK(WhyImeUnknown(zh, reading) == ImeBlindness::None);
    CHECK(WhyImeUnknown(refused, reading) == ImeBlindness::NoInputMethod);
    reading.hasImeWindow = true;
    reading.error = kErrorAccessDenied;
    CHECK(WhyImeUnknown(refused, reading) == ImeBlindness::HigherPrivilege);
    reading.error = kErrorTimeout;
    CHECK(WhyImeUnknown(refused, reading) == ImeBlindness::Busy);
    reading.error = 0;
    CHECK(WhyImeUnknown(refused, reading) == ImeBlindness::Silent);
    CHECK(std::string(Describe(ImeBlindness::None)).empty());
    CHECK(std::string(Describe(ImeBlindness::HigherPrivilege)).find("administrator") != std::string::npos);
    std::printf("input method state (layout, answer, switch keys, unreadable window): ok\n");
}

void TestTeardownQueueContracts() {
    {
        rcs::TeardownQueue q;
        int ran = 0;
        q.Post([&] { ran++; });
        CHECK(ran == 1);
        CHECK(!q.Running());
    }
    {
        rcs::TeardownQueue q;
        q.Start();
        CHECK(q.Running());
        std::mutex mu;
        std::vector<int> order;
        for (int i = 0; i < 8; i++) {
            q.Post([&, i] {
                std::lock_guard lock(mu);
                order.push_back(i);
            });
        }
        q.Stop();
        CHECK(!q.Running());
        CHECK(order.size() == 8);
        for (int i = 0; i < 8 && i < int(order.size()); i++) CHECK(order[size_t(i)] == i);
        q.Stop();
    }
    {
        rcs::TeardownQueue q;
        q.Start();
        std::atomic<int> ran{0};
        q.Post([] { throw std::runtime_error("boom"); });
        q.Post([&] { ran++; });
        q.Stop();
        CHECK(ran.load() == 1);
        CHECK(q.Errors() >= 1);  // the worker survived the throw and counted it (Loop catch(...) path)
    }
    {
        rcs::TeardownQueue q;
        q.Start();
        std::promise<void> gate;
        q.Post([&] { gate.get_future().wait(); });
        std::atomic<int> after{0};
        q.Post([&] { after++; });
        CHECK(after.load() == 0);
        gate.set_value();
        q.Stop();
        CHECK(after.load() == 1);
    }
    std::printf("teardown queue (inline, FIFO, drain, exception, async): ok\n");
}

// Bounded poll: returns true when pred() became true within maxMs (1 ms ticks). Used everywhere a
// worker thread's asynchronous completion must be observed; a timeout is a CHECK failure, never a
// hang - the suite must stay runnable under parallel gate load.
static bool WaitUntilBounded(const std::function<bool()>& pred, int maxMs) {
    for (int i = 0; i < maxMs; i++) {
        if (pred()) return true;
        rc::SleepMs(1);
    }
    return pred();
}

void TestTeardownQueueSelfStopContract() {
    // R32-G new-semantics regression for teardown_queue.h (zero-coverage area flagged by the D/H
    // reviews): generation-scoped stop latch, Stop() from inside a task, Start-after-Stop revival,
    // and the immortal RetirePool contract.

    // (1) A task calls Stop() on its own queue: must not deadlock and must not terminate. Stop on
    //     the worker thread only latches this generation; the queued remainder of the same
    //     generation still drains (Stop = "drain then stop", not "abort"), SelfStopped() reports
    //     the handover, and Post while not running executes inline so nothing is ever lost.
    {
        rcs::TeardownQueue q;
        q.Start();
        std::atomic<bool> stoppedFromTask{false};
        std::atomic<int> tail{0};
        q.Post([&] { q.Stop(); stoppedFromTask = true; });
        q.Post([&] { tail++; });
        q.Post([&] { tail++; });
        CHECK(WaitUntilBounded([&] { return tail.load() == 2; }, 2000));  // drain after self-Stop
        CHECK(stoppedFromTask.load());
        CHECK(q.SelfStopped());
        int inlineRan = 0;
        q.Post([&] { inlineRan++; });  // queue is stopped again -> inline execution, never dropped
        CHECK(inlineRan == 1);
        // An off-thread Stop() afterwards must take over the abandoned handle and return.
        CHECK(WaitUntilBounded([&] { return !q.Running(); }, 2000));
        q.Stop();
        CHECK(!q.Running());
    }

    // (2) The P1-4 window: an off-thread Stop() is blocked joining a busy worker while Start() and
    //     new Posts overlap it. Requirement: the old worker still leaves (its generation's latch is
    //     never undone by the newer Start), the blocked join returns in bounded time, and every
    //     posted task runs exactly once - the queued tail task is migrated to the new generation,
    //     not dropped and not double-run.
    {
        rcs::TeardownQueue q2;
        q2.Start();
        std::atomic<bool> inGate{false};
        std::promise<void> gate;
        std::shared_future<void> gateFu(gate.get_future());
        q2.Post([&] { inGate = true; gateFu.wait(); });
        CHECK(WaitUntilBounded([&] { return inGate.load(); }, 2000));
        std::atomic<int> tailQ{0}, newQ{0};
        std::atomic<bool> stopReturned{false};
        q2.Post([&] { tailQ++; });  // queued behind the blocked task; unrun at Stop time
        std::thread stopper([&] { q2.Stop(); stopReturned = true; });
        CHECK(WaitUntilBounded([&] { return !q2.Running(); }, 2000));  // Stop latched + handed over
        q2.Start();          // overlaps the in-flight join: old handle already moved out
        CHECK(q2.Running()); // the new generation must not be fooled by the stale latch
        q2.Post([&] { newQ++; });
        gate.set_value();    // the old worker wakes here; it must observe gen1 != m_generation and leave
        CHECK(WaitUntilBounded([&] { return stopReturned.load(); }, 2000));  // bounded join (P1-4)
        if (stopReturned.load()) stopper.join();
        else stopper.detach();  // regression path: a hung join must fail the check, not hang the suite
        q2.Stop();
        CHECK(tailQ.load() == 1);  // migrated by the generation bump, ran exactly once
        CHECK(newQ.load() == 1);
    }

    // (3) A task on its own worker calls Start() after self-Stop(): must be refused (accepting it
    //     would overwrite the joinable handle of the running thread = std::terminate), must be
    //     counted in Errors(), and must leave the queue stopped. A later off-thread Start revives
    //     it by detaching the leftover handle (the self-stopped loop is already exiting).
    {
        rcs::TeardownQueue q3;
        q3.Start();
        std::atomic<int> selfTasks{0};
        q3.Post([&] {
            q3.Stop();
            q3.Start();  // this IS the worker thread -> refuse, never terminate
            selfTasks++;
        });
        q3.Post([&] { selfTasks++; });
        CHECK(WaitUntilBounded([&] { return selfTasks.load() == 2; }, 2000));
        CHECK(q3.Errors() >= 1);   // the refusal is accounted for, not swallowed
        CHECK(!q3.Running());      // refused -> queue really stayed stopped (no zombie loop)
        CHECK(q3.SelfStopped());   // diagnostic bit is sticky: Start never clears it (header contract)
        q3.Start();                // off-thread now: detach leftover, fresh generation
        CHECK(q3.Running());
        std::atomic<int> revived{0};
        q3.Post([&] { revived++; });
        q3.Stop();
        CHECK(revived.load() == 1);  // the revived generation executes its work
    }

    // (4) RetirePool::Global(): the immortal, unordered pool. Contracts tested: the caller never
    //     runs the task itself (detached threads), a blocked task cannot stall the next teardown,
    //     WaitIdle is a bounded convergence point, exceptions are counted without killing the pool,
    //     and an object whose last reference lives in a task is destroyed by the pool, not lost.
    {
        rcs::RetirePool& pool = rcs::RetirePool::Global();
        WaitUntilBounded([&] { return pool.Live() == 0; }, 2000);  // convergence guard (nobody else uses it here)
        CHECK(pool.Live() == 0);
        CHECK(pool.Post(nullptr));  // empty task: "no thread needed" is success, not a drop
        std::atomic<int> ran{0};
        std::atomic<bool> offThread{true};
        std::atomic<bool> secondRan{false};
        std::promise<void> busy;
        std::shared_future<void> busyFu(busy.get_future());
        const std::thread::id mainId = std::this_thread::get_id();
        CHECK(pool.Post([&] {
            offThread = (std::this_thread::get_id() != mainId);
            busyFu.wait();  // simulate a slow destructor join
            ran++;
        }));
        CHECK(pool.Post([&] { secondRan = true; ran++; }));
        // Requirement: per-task threads, no ordering promise - the second teardown must proceed
        // while the first is still blocked (a FIFO stall here is what R32 P0-4 fixed).
        CHECK(WaitUntilBounded([&] { return secondRan.load(); }, 2000));
        busy.set_value();
        CHECK(pool.WaitIdle(rcs::kRetireWaitMs));
        CHECK(ran.load() == 2);
        CHECK(offThread.load());
        CHECK(pool.Live() == 0);
        const unsigned e0 = pool.Errors();
        CHECK(pool.Post([] { throw std::runtime_error("retire boom"); }));
        CHECK(pool.WaitIdle(rcs::kRetireWaitMs));
        CHECK(pool.Errors() == e0 + 1);  // counted...
        int aliveMark = 0;               // ...and the pool keeps accepting work afterwards
        CHECK(pool.Post([&] { aliveMark = 1; }));
        CHECK(pool.WaitIdle(rcs::kRetireWaitMs));
        CHECK(aliveMark == 1);
        struct Probe {
            std::atomic<bool>* gone;
            ~Probe() { gone->store(true); }
        };
        std::atomic<bool> destroyed{false};
        std::promise<void> hold;
        std::shared_future<void> holdFu(hold.get_future());
        {
            // NOTE: construct in place via new - make_shared<Probe>(Probe{...}) would run a
            // temporary Probe's destructor and set the flag before the task ever starts.
            auto sp = std::shared_ptr<Probe>(new Probe{&destroyed});
            CHECK(sp.use_count() == 1);
            CHECK(pool.Post([sp, holdFu] { holdFu.wait(); }));  // task holds the last reference
            sp.reset();
            CHECK(!destroyed.load());  // object must stay alive while its retainer task runs
            hold.set_value();
            CHECK(pool.WaitIdle(rcs::kRetireWaitMs));
        }
        CHECK(destroyed.load());  // released on the pool thread by the time WaitIdle returns
        {
            // R33: the same promise pinned deterministically. Whether WaitIdle() observed a destructor
            // that had already run is a scheduling race - a machine can win it forever, which is how
            // Post() releasing the live count before the thread machinery destroyed the closure survived
            // this long. The destructor itself does not race: it runs on the pool thread synchronously
            // after the task body returns, so the count it reads is fixed by construction. Post() must
            // drop the callable (and everything it captured) before Finish(), so a retired object must
            // still see itself counted.
            struct CountedProbe {
                rcs::RetirePool* pool;
                std::atomic<size_t>* liveAtDtor;
                ~CountedProbe() { liveAtDtor->store(pool->Live()); }
            };
            std::atomic<size_t> liveAtDtor{0};
            std::atomic<bool> bodyRan{false};
            auto sp = std::shared_ptr<CountedProbe>(new CountedProbe{&pool, &liveAtDtor});
            CHECK(pool.Post([sp, &bodyRan] { bodyRan.store(true); }));
            sp.reset();
            CHECK(pool.WaitIdle(rcs::kRetireWaitMs));
            CHECK(bodyRan.load());
            CHECK(liveAtDtor.load() >= 1);  // retired while still counted, i.e. strictly before idle
            CHECK(pool.Live() == 0);
        }
    }

    std::printf("teardown queue self-stop + generation + retire pool (no deadlock, bounded join, "
                "revival, inline post, pool isolation): ok\n");
}

void TestDesktopRebuildBackoff() {
    CHECK(rcs::ComputeDesktopInitRetryDelayMs(0) == 200);
    CHECK(rcs::ComputeDesktopInitRetryDelayMs(1) == 400);
    CHECK(rcs::ComputeDesktopInitRetryDelayMs(2) == 800);
    CHECK(rcs::ComputeDesktopInitRetryDelayMs(3) == 1600);
    CHECK(rcs::ComputeDesktopInitRetryDelayMs(4) == 2000);
    CHECK(rcs::ComputeDesktopInitRetryDelayMs(100) == 2000);
    for (uint32_t i = 1; i < 64; i++) {
        const int64_t a = rcs::ComputeDesktopInitRetryDelayMs(i - 1);
        const int64_t b = rcs::ComputeDesktopInitRetryDelayMs(i);
        CHECK(b >= a);
        CHECK(b <= 2000);
    }
    std::printf("desktop rebuild backoff (200..2000 capped, monotonic): ok\n");
}

// ROUND15: StreamServer::HandleHello must drop a Hello whose clientNonce fails
// rc::SessionNonceSafe or exceeds 64 bytes BEFORE any per-device state exists
// (stream_server.cpp: `clientNonce.size() > 64`), while a nonce exactly at the
// bound goes through the normal pending-approval path. This branch had zero
// coverage before (round13c audit). The server runs unstarted: HandleHello is
// called directly with a loopback peer, the socket is never bound (SendTo on it
// returns false), no thread starts and no datagram reaches any real port.
void TestHelloNonceLengthRejection() {
    rcs::SettingsStore::Get().Update([](rcs::Settings& s) {
        s.requireApproval = true;  // every Hello must land in pending approval
        s.trustedDevices.clear();  // nothing pre-trusted
    });
    rcs::StreamServer server;
    int approvals = 0;
    server.SetApprovalCallback([&approvals](const rcs::HelloInfo&) { ++approvals; });

    // A Hello only reaches the approval bookkeeping when it proves an identity:
    // MayBindApproval refuses an empty deviceKey. So every packet carries a real
    // Ed25519 signature over exactly the nonce it ships.
    const rc::crypto::IdentitySeed seed = rc::crypto::NewIdentitySeed();
    const rc::crypto::Key identity = rc::crypto::IdentityPublicKey(seed);
    const rc::crypto::KeyPair connection = rc::crypto::KeyPair::Generate();
    const rc::NetAddress from{0x7F000001u, 40000};  // 127.0.0.1, host byte order
    constexpr int64_t kWindowNs = 60'000'000'000LL;

    auto sendHello = [&](const std::string& nonce, const std::string& deviceId) {
        const rc::crypto::Signature sig = rc::crypto::SignConnection(seed, connection.publicKey, nonce);
        rc::HandshakePacket hello;
        hello.type = rc::PacketType::Hello;
        hello.publicKey = connection.publicKey;
        const rcs::json j{
            {"deviceId", deviceId},
            {"deviceName", "Nonce Test Headset"},
            {"model", "test"},
            {"appVersion", "1.0"},
            {"nonce", nonce},
            {"deviceKey", rc::HexEncode(identity.data(), identity.size())},
            {"deviceSig", rc::HexEncode(sig.data(), sig.size())},
        };
        hello.json = j.dump();
        const std::vector<uint8_t> bytes = rc::BuildHandshake(hello);
        server.HandleHello(bytes.data(), bytes.size(), from);
    };

    // 1) size() == 64: exactly at the bound -> accepted, parked as pending approval.
    sendHello(std::string(64, 'a'), "nonce-dev-64");
    CHECK(approvals == 1);
    CHECK(server.StillAsking("nonce-dev-64", kWindowNs));

    // 2) size() == 65: one byte over -> rejected before any device state exists.
    sendHello(std::string(65, 'b'), "nonce-dev-65");
    CHECK(approvals == 1);
    CHECK(!server.StillAsking("nonce-dev-65", kWindowNs));

    // 3) Far over the bound: 129 (also past SessionNonceSafe's own 128-byte cap),
    //    1024, and 4096 (beyond even the 2048-byte datagram ReceiveLoop could
    //    ever deliver) -> all rejected, no crash, no out-of-bounds read.
    sendHello(std::string(129, 'c'), "nonce-dev-129");
    CHECK(approvals == 1);
    CHECK(!server.StillAsking("nonce-dev-129", kWindowNs));
    sendHello(std::string(1024, 'd'), "nonce-dev-1024");
    CHECK(approvals == 1);
    CHECK(!server.StillAsking("nonce-dev-1024", kWindowNs));
    sendHello(std::string(4096, 'e'), "nonce-dev-4096");
    CHECK(approvals == 1);
    CHECK(!server.StillAsking("nonce-dev-4096", kWindowNs));

    // 4) size() == 0: an empty nonce passes SessionNonceSafe and the 64-byte
    //    bound, so the current behaviour accepts it. Pinned here so any change
    //    to that is a deliberate decision, not a silent drift.
    sendHello(std::string(), "nonce-dev-0");
    CHECK(approvals == 2);
    CHECK(server.StillAsking("nonce-dev-0", kWindowNs));

    // None of the paths above may leave a session behind.
    CHECK(server.ActiveSession() == nullptr);
    std::printf("hello nonce length rejection (64 accepted, 65/129/1024/4096 dropped, "
                "0 accepted, no session): ok\n");
}

// Space Drag / Space Turn: playspace offset math, seqlock fallback, and the
// offline hotkey state machine (no Win32 hook thread involved).
void TestPlayspaceOffsetMathAndHotkeyState() {
    const float pivot[3] = {0.f, 0.f, 0.f};

    // 1. Zero offset is an exact no-op passthrough.
    {
        rcvr::BridgePose pose{};
        pose.position[0] = 0.1f; pose.position[1] = 0.2f; pose.position[2] = -0.3f;
        pose.orientation[3] = 1.0f;
        pose.linearVelocity[0] = 0.5f; pose.linearVelocity[2] = -0.2f;
        rcvr::PlayspaceOffset zero{};
        rcvr::ApplyPlayspaceOffset(pose, pivot, zero);
        CHECK(std::fabs(pose.position[0] - 0.1f) < 1e-5f);
        CHECK(std::fabs(pose.position[1] - 0.2f) < 1e-5f);
        CHECK(std::fabs(pose.position[2] + 0.3f) < 1e-5f);
        CHECK(std::fabs(pose.linearVelocity[0] - 0.5f) < 1e-5f);
        CHECK(std::fabs(pose.linearVelocity[2] + 0.2f) < 1e-5f);
    }

    // 2. 90° yaw rotates local forward/velocity to world space; inverse restores local space.
    {
        rcvr::PlayspaceOffset ps{};
        ps.yawRad = rcvr::kPlayspacePi / 2.0f;
        rcvr::BridgePose pose{};
        pose.position[2] = -0.5f;          // local forward (-Z)
        pose.orientation[3] = 1.0f;
        pose.linearVelocity[2] = -0.2f;
        rcvr::ApplyPlayspaceOffset(pose, pivot, ps);
        CHECK(std::fabs(pose.position[0] + 0.5f) < 1e-4f);  // R_y(90°) * (0,0,-1) -> (-1,0,0)
        CHECK(std::fabs(pose.position[2]) < 1e-4f);
        CHECK(std::fabs(pose.linearVelocity[0] + 0.2f) < 1e-4f);
        CHECK(std::fabs(pose.linearVelocity[2]) < 1e-4f);
        // World yaw quaternion q_yaw(90°) = (0, sin(45°), 0, cos(45°)).
        CHECK(std::fabs(pose.orientation[1] - 0.7071068f) < 1e-4f);
        CHECK(std::fabs(pose.orientation[3] - 0.7071068f) < 1e-4f);
        rcvr::RemovePlayspaceOffset(pose, pivot, ps);
        CHECK(std::fabs(pose.position[2] + 0.5f) < 1e-4f);
        CHECK(std::fabs(pose.position[0]) < 1e-4f);
        CHECK(std::fabs(pose.orientation[1]) < 1e-4f);
        CHECK(std::fabs(pose.orientation[3] - 1.0f) < 1e-4f);
    }

    // 3. Combined offset + yaw: movement speed can be zeroed; inverse restores local pose.
    {
        rcvr::PlayspaceOffset ps{};
        ps.offset[0] = 1.0f; ps.offset[1] = 0.2f; ps.offset[2] = -0.5f;
        ps.yawRad = rcvr::kPlayspacePi / 4.0f;
        rcvr::BridgePose pose{};
        pose.position[0] = 0.2f; pose.position[1] = 0.1f; pose.position[2] = -0.4f;
        pose.orientation[3] = 1.0f;
        pose.linearVelocity[0] = 0.3f; pose.angularVelocity[1] = 0.1f;
        rcvr::ApplyPlayspaceOffset(pose, pivot, ps, true /*zeroVelocity*/);
        CHECK(std::fabs(pose.linearVelocity[0]) < 1e-6f);
        CHECK(std::fabs(pose.linearVelocity[1]) < 1e-6f);
        CHECK(std::fabs(pose.linearVelocity[2]) < 1e-6f);
        CHECK(std::fabs(pose.angularVelocity[0]) < 1e-6f);
        CHECK(std::fabs(pose.angularVelocity[1]) < 1e-6f);
        CHECK(std::fabs(pose.angularVelocity[2]) < 1e-6f);
        rcvr::RemovePlayspaceOffset(pose, pivot, ps);
        CHECK(std::fabs(pose.position[0] - 0.2f) < 1e-4f);
        CHECK(std::fabs(pose.position[1] - 0.1f) < 1e-4f);
        CHECK(std::fabs(pose.position[2] + 0.4f) < 1e-4f);
        CHECK(std::fabs(pose.orientation[3] - 1.0f) < 1e-4f);
    }

    // 4. Latch: failed read keeps the previous frame; offline streamer resets to zero.
    {
        rcvr::PlayspaceLatch latch{};
        rcvr::PlayspaceOffset prev{};
        prev.offset[0] = 0.7f;
        latch.current = prev;
        rcvr::PlayspaceOffset kept = latch.Update(true, false, rcvr::PlayspaceOffset{});
        CHECK(std::fabs(kept.offset[0] - 0.7f) < 1e-5f);
        rcvr::PlayspaceOffset offline = latch.Update(false, true, prev);
        CHECK(rcvr::IsZeroPlayspaceOffset(offline));
    }

    // 5. Seqlock: consistent snapshot readable; torn (odd seqlock) read rejected.
    {
        rcvr::Shared shm{};
        rcvr::PlayspaceOffset want{};
        want.offset[0] = 1.25f;
        want.yawRad = 0.3f;
        rcvr::WritePlayspace(&shm, want);
        rcvr::PlayspaceOffset got{};
        CHECK(rcvr::ReadPlayspace(&shm, got));
        CHECK(rcvr::PlayspaceOffsetNearEqual(want, got, 1e-3f));
        shm.playspaceSeqlock = 1;  // torn: writer active, reader must retry and reject
        rcvr::PlayspaceOffset torn{};
        CHECK(!rcvr::ReadPlayspace(&shm, torn));
    }

    // 6. Hotkey state machine: modifier gate, swallow rules, focus/loss and timeout.
    {
        rcs::PlayspaceHotkeyConfig cfg{};
        cfg.enabled = true;
        cfg.moveSpeedMps = 1.0f;
        cfg.turnSpeedDegPerSec = 90.0f;
        rcs::PlayspaceHotkeyState state;
        state.Configure(cfg);
        const int64_t t0 = rcvr::QpcNowNs();

        // Modifier not held: action key passes straight through.
        CHECK(!state.OnKeyEvent('W', true, t0));
        // Hold Ctrl+Alt, then action key-down is swallowed.
        CHECK(!state.OnKeyEvent(rcs::PlayspaceHotkeyState::kVkControl, true, t0));
        CHECK(!state.OnKeyEvent(rcs::PlayspaceHotkeyState::kVkMenu, true, t0));
        CHECK(state.OnKeyEvent('W', true, t0));
        const rcs::PlayspaceDelta d1 = state.Tick(t0 + 16'000'000LL, 0.f);
        CHECK(d1.dz < 0.f);  // forward

        // Releasing the modifier clears actions; next tick produces no delta.
        CHECK(!state.OnKeyEvent(rcs::PlayspaceHotkeyState::kVkControl, false, t0));
        const rcs::PlayspaceDelta d2 = state.Tick(t0 + 32'000'000LL, 0.f);
        CHECK(!d2.NonZero());

        // Stale-key timeout (>2 s with no new key event) auto-stops the action.
        CHECK(!state.OnKeyEvent(rcs::PlayspaceHotkeyState::kVkControl, true, t0));
        CHECK(!state.OnKeyEvent(rcs::PlayspaceHotkeyState::kVkMenu, true, t0));
        CHECK(state.OnKeyEvent('D', true, t0));
        const rcs::PlayspaceDelta d3 = state.Tick(t0 + 3'000'000'000LL, 0.f);
        CHECK(!d3.NonZero());

        // Disabled: never swallow any key.
        rcs::PlayspaceHotkeyState off;
        rcs::PlayspaceHotkeyConfig offCfg{};
        offCfg.enabled = false;
        off.Configure(offCfg);
        CHECK(!off.OnKeyEvent('W', true, t0));
        CHECK(!off.OnKeyEvent('W', false, t0));
    }

    // 7. Clamp: sanitize bounds absurd translations, AddPlayspaceDelta stays
    //    bounded under extreme/NaN/Inf deltas, and Reset still zeroes instantly.
    {
        rcvr::PlayspaceOffset huge{};
        huge.offset[0] = 1e30f;
        huge.offset[1] = -std::numeric_limits<float>::infinity();
        huge.offset[2] = std::numeric_limits<float>::quiet_NaN();
        huge.yawRad = 1000.f;
        const rcvr::PlayspaceOffset clean = rcvr::SanitizePlayspaceOffset(huge);
        CHECK(clean.offset[0] == rcvr::kPlayspaceMaxOffsetM);   // finite huge -> clamped
        CHECK(clean.offset[1] == 0.f);                          // -inf -> zeroed
        CHECK(clean.offset[2] == 0.f);                          // NaN -> zeroed
        CHECK(std::fabs(clean.yawRad) <= rcvr::kPlayspacePi);

        rcs::VrBridgeHost host;  // unstarted: keeps in-memory state, no shared write
        for (int i = 0; i < 4000; i++) host.AddPlayspaceDelta(0.f, 0.f, -1.f, 0.f);
        CHECK(host.GetPlayspaceOffset().offset[2] == -rcvr::kPlayspaceMaxOffsetM);
        host.AddPlayspaceDelta(std::numeric_limits<float>::quiet_NaN(),
                               std::numeric_limits<float>::infinity(),
                               0.f, 1e9f);
        CHECK(std::isfinite(host.GetPlayspaceOffset().offset[1]));
        CHECK(std::fabs(host.GetPlayspaceOffset().yawRad) <= rcvr::kPlayspacePi);
        host.ResetPlayspaceOffset();
        // Near-FLT_MAX accumulation saturates at the clamp bound and stays finite.
        for (int i = 0; i < 8; i++) host.AddPlayspaceDelta(std::numeric_limits<float>::max(), 0.f, 0.f, 0.f);
        CHECK(host.GetPlayspaceOffset().offset[0] == rcvr::kPlayspaceMaxOffsetM);
        CHECK(std::isfinite(host.GetPlayspaceOffset().offset[0]));
        host.ResetPlayspaceOffset();
        CHECK(rcvr::IsZeroPlayspaceOffset(host.GetPlayspaceOffset()));
    }

    std::printf("playspace_offset_math_hotkey: ok\n");
}


static void TestMicVolumePolicy() {
    // Route policy: Steam's driver applies Windows' recording volume itself, so the streamer must
    // not multiply by it a second time; RinCast's own driver never applies it, so we still do.
    CHECK(!rc::ShouldApplyManualEndpointVolume("steam"));
    CHECK(rc::ShouldApplyManualEndpointVolume("rincast"));
    CHECK(!rc::ShouldApplyManualEndpointVolume(""));

    // Regression math from the field report ("mic needs 300%"): Windows at 31% (-8.33 dB) used to
    // be multiplied twice -> 0.147x. With the Steam route policy it is not applied by us at all.
    const double manualAtMinus8 = rc::ManualEndpointVolumeGain(-8.33, false, true);
    CHECK(std::fabs(manualAtMinus8 - 0.3834) < 0.001);
    CHECK(manualAtMinus8 * manualAtMinus8 < 0.16);  // what the old double application produced
    const double newSteam = rc::ManualEndpointVolumeGain(-8.33, false,
        rc::ShouldApplyManualEndpointVolume("steam"));
    CHECK(newSteam == 1.0);

    // Never amplifies above unity, honors mute, and ignores the level when disabled.
    CHECK(rc::ManualEndpointVolumeGain(0.0, false, true) == 1.0);
    CHECK(rc::ManualEndpointVolumeGain(10.25, false, true) == 1.0);   // +10.25 dB on some capture node
    CHECK(rc::ManualEndpointVolumeGain(30.0, false, true) == 1.0);    // non-linear scale 100% position
    CHECK(rc::ManualEndpointVolumeGain(-8.33, true, true) == 0.0);    // mute stays mute
    CHECK(rc::ManualEndpointVolumeGain(std::numeric_limits<double>::quiet_NaN(), false, true) == 1.0);


    // Bisection against the measured scalar->dB curve of Steam Streaming Microphone
    // ([-96..+30] dB, 0 dB at scalar ~0.537, not at 1.0).
    struct Point { double s; double db; };
    static const Point kCurve[] = {
        {0.00, -96.0}, {0.05, -35.82}, {0.10, -25.43}, {0.15, -19.31}, {0.20, -14.96},
        {0.25, -11.59}, {0.30, -8.82}, {0.35, -6.49}, {0.40, -4.46}, {0.45, -2.68},
        {0.50, -1.08}, {0.55, 0.38}, {0.60, 1.90}, {0.65, 3.59}, {0.70, 5.49},
        {0.75, 7.67}, {0.80, 10.21}, {0.85, 13.26}, {0.90, 17.09}, {0.95, 22.21}, {1.00, 30.0}
    };
    auto dbAt = [](double s) {
        const size_t n = sizeof(kCurve) / sizeof(kCurve[0]);
        if (s <= kCurve[0].s) return kCurve[0].db;
        for (size_t i = 1; i < n; ++i) {
            if (s <= kCurve[i].s) {
                const double t = (s - kCurve[i - 1].s) / (kCurve[i].s - kCurve[i - 1].s);
                return kCurve[i - 1].db + (kCurve[i].db - kCurve[i - 1].db) * t;
            }
        }
        return kCurve[n - 1].db;
    };
    // Converges to unity from several starting positions, in few steps, never picking 1.0 (=+30 dB).
    {
        rc::UnityScalarSearch search;
        double s = search.NextScalar();
        for (int i = 0; i < 40; ++i) {
            if (!search.Observe(s, dbAt(s))) break;
            s = search.NextScalar();
        }
        const double best = search.BestScalar(1.0);
        CHECK(std::fabs(dbAt(best)) <= rc::kUnityVolumeToleranceDb);
        CHECK(best > 0.50 && best < 0.58);
        CHECK(search.Iterations() <= 18);
    }
    // Already-unity levels are left untouched; non-finite measurements never destroy the setting.
    CHECK(rc::IsUnityLevelWithinTolerance(0.0));
    CHECK(rc::IsUnityLevelWithinTolerance(0.2));
    CHECK(!rc::IsUnityLevelWithinTolerance(1.5));
    CHECK(!rc::IsUnityLevelWithinTolerance(std::numeric_limits<double>::quiet_NaN()));
    {
        rc::UnityScalarSearch search;
        CHECK(!search.Observe(std::numeric_limits<double>::quiet_NaN(), -5.0));
        CHECK(std::fabs(search.BestScalar(0.31) - 0.31) < 1e-9);  // nothing measured -> original
    }
    std::printf("mic_volume_policy: ok\n");
}

int main() {
    CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    InitIsolatedDataDir();
    TestMicVolumePolicy();
    TestPcSettingsAndPersistence();
    TestPcSettingsMalformedAndIsolated();
    TestHmdLogTextHelpers();
    TestLogVerbosityFilter();
    TestPcSettingsLogPrivacyAndDiff();
    TestVrBridgeHostAndClient();
    TestVrBridgeHostHapticsRaceAndBurst();
    TestRealGpuFoveatorAndColorConverter();
    TestRealGpuSharedTypelessVrTexture();
    TestClassifyAcquireAbandoned();
    TestAcquireKeyedDeadline();
    TestVrDeviceGateBudget();
    TestRealGpuFoveatorHalfTexel();
    TestVrDiagMath();
    TestVideoSenderLiveAndFeedback();
    TestNetworkOptDefaults();
    TestRecoveryEpisodeDedup();
    TestLayerReprojection();
    Test10BitPipelineDitherStereoAndSrgb();
    TestSlicedEncodingConfigAndNvencIdr();
    TestPresetLatencyBudget();
    TestOscEyeReceiverAndSettings();
    TestOscEyeMultiSourceHotplug();
    TestMfEncoderBounds();
    TestInputWheelAndFaceShareSanitize();
    TestInputQueueFreshness();
    TestHttpValidationGuards();
    TestPortMapperParsingGuards();
    TestGameLibraryAndMonitorGuards();
    TestDesktopCaptureCursorBounds();
    TestGpuAndQuadRendererBounds();
    TestUtilBoundsAndBase64();
    TestSteamVrParsingGuards();
    TestTextBatchingAndProducerLiveness();
    TestVrBridgeRestartAndDriverTiming();
    TestServiceSessionAndCaptureReconnectPolicy();
    TestHttpUrlAndPortMapperGatewayGuards();
    TestStreamerSettingsAndAtomicWriteHardening();
    TestVrBridgeConcurrentStressAndRecovery();
    TestNamedPipeRestartRotationStress();
    TestExtremeGpuNvencAndLeakSoak();
    TestCrossGpuEncoderDisplayCompatibility();
    TestLatencyQualityAuditRegressions();
    TestAudioLevelMeter();
    TestImeState();
    TestTeardownQueueContracts();
    TestTeardownQueueSelfStopContract();
    TestDesktopRebuildBackoff();
    TestHelloNonceLengthRejection();
    CHECK(rc::RunAudioAecTests());
    {
        // Multi-monitor negative-coordinate virtual desktop cursor mapping & clamping
        LONG dx = -1, dy = -1;
        const RECT leftAbove{-1920, -1080, 0, 0};
        const RECT primary{0, 0, 1920, 1080};
        CHECK(rcs::input::ComputeVirtualDesktopCursor(leftAbove, 0.f, 0.f, -1920, -1080, 3840, 2160, dx, dy));
        CHECK(dx == 0 && dy == 0);
        CHECK(rcs::input::ComputeVirtualDesktopCursor(leftAbove, 1.f, 1.f, -1920, -1080, 3840, 2160, dx, dy));
        CHECK(dx > 32000 && dx < 33000 && dy > 32000 && dy < 33000);
        CHECK(rcs::input::ComputeVirtualDesktopCursor(primary, 1.f, 1.f, -1920, -1080, 3840, 2160, dx, dy));
        CHECK(dx == 65535 && dy == 65535);
        // Stale negative-coordinate monitor after unplug clamps cleanly to [0, 65535]
        CHECK(rcs::input::ComputeVirtualDesktopCursor(leftAbove, 0.f, 0.f, 0, 0, 1920, 1080, dx, dy));
        CHECK(dx == 0 && dy == 0);
        // Reject non-finite inputs, zero virtual desktop metrics, and degenerate monitor rects
        CHECK(!rcs::input::ComputeVirtualDesktopCursor(primary, std::numeric_limits<float>::quiet_NaN(), 0.5f, 0, 0, 1920, 1080, dx, dy));
        CHECK(!rcs::input::ComputeVirtualDesktopCursor(primary, 0.5f, 0.5f, 0, 0, 0, 1080, dx, dy));
        const RECT badRect{100, 100, 100, 200};
        CHECK(!rcs::input::ComputeVirtualDesktopCursor(badRect, 0.5f, 0.5f, 0, 0, 1920, 1080, dx, dy));

        // VrBridgeHost::SlotTexture out-of-range bounds guard
        rcs::VrBridgeHost unstartedBridge;
        CHECK(unstartedBridge.SlotTexture(-1) == nullptr);
        CHECK(unstartedBridge.SlotTexture(rcvr::kFrameSlots) == nullptr);

        // VideoSender concurrent SetProfile / Profile / OnFeedback stress (no data race)
        SenderLoopbackPair loop;
        CHECK(loop.Open());
        loop.Start();
        rcs::VideoSender sender(loop.sendConn.get(), rc::kVrStreamId, rc::VideoCodec::HEVC, 100'000, 5, true);
        std::atomic<bool> stop{false};
        std::thread profileMutator([&] {
            const rc::StreamProfile profiles[3] = {
                rc::StreamProfile::LowLatency, rc::StreamProfile::Balanced, rc::StreamProfile::Quality};
            for (int i = 0; i < 400; ++i) {
                sender.SetProfile(profiles[i % 3]);
                (void)sender.Profile();
            }
            stop.store(true, std::memory_order_release);
        });
        int64_t tNs = 10'000'000'000LL;
        while (!stop.load(std::memory_order_acquire)) {
            rc::VideoFeedbackPayload fb{};
            fb.streamId = rc::kVrStreamId;
            fb.queueDelayMs = 30.0f;
            fb.fragmentsReceived = 100;
            sender.OnFeedback(fb, tNs);
            tNs += 50'000'000LL;
        }
        profileMutator.join();
        CHECK(sender.TargetBitrateKbps() > 0);
        std::printf("streamer runtime-hardening regressions: ok\n");
    }
    {
        constexpr int kFrame = rc::MicDenoiseDd::kWinSize;  // 480 samples (10 ms @ 48 kHz)
        constexpr int kFramesPerSec = 100;                  // 1.0 s = 100 x 10 ms

        auto nextLcgNoise = [](uint32_t& state, float amp) -> float {
            state = state * 1664525u + 1013904223u;
            const float u = static_cast<float>(state >> 8) * (1.0f / 16777216.0f);
            return (u * 2.0f - 1.0f) * amp;
        };

        // 1. Silence in -> silence out: 1 s of zeros leaves |sample| <= 1e-6 everywhere (no DC, no NaN).
        // Tolerance 1e-6 accounts for single-precision FFT/IFFT rounding.
        {
            rc::MicDenoiseDd dd;
            std::array<float, kFrame> frame{};
            for (int f = 0; f < kFramesPerSec; ++f) {
                frame.fill(0.0f);
                dd.Process(frame.data());
                for (int i = 0; i < kFrame; ++i) {
                    const float s = frame[static_cast<std::size_t>(i)];
                    CHECK(std::isfinite(s));
                    CHECK(std::fabs(s) <= 1e-6f);
                }
            }
            CHECK(std::isfinite(dd.LastMeanGainDb()));
            CHECK(std::isfinite(dd.LastSpeechProb()));
        }

        // 2. No NaN/Inf on adversarial input: zeros, +/-1e9, alternating +-1, single impulse.
        {
            rc::MicDenoiseDd dd;
            std::array<float, kFrame> frame{};

            frame.fill(0.0f);
            dd.Process(frame.data());
            for (float s : frame) CHECK(std::isfinite(s));

            frame.fill(1e9f);
            dd.Process(frame.data());
            for (float s : frame) CHECK(std::isfinite(s));

            frame.fill(-1e9f);
            dd.Process(frame.data());
            for (float s : frame) CHECK(std::isfinite(s));

            for (int i = 0; i < kFrame; ++i) {
                frame[static_cast<std::size_t>(i)] = ((i & 1) == 0) ? 1.0f : -1.0f;
            }
            dd.Process(frame.data());
            for (float s : frame) CHECK(std::isfinite(s));

            frame.fill(0.0f);
            frame[0] = 1.0f;
            dd.Process(frame.data());
            for (float s : frame) CHECK(std::isfinite(s));

            CHECK(std::isfinite(dd.LastMeanGainDb()));
            CHECK(dd.LastMeanGainDb() <= 0.01f);
            CHECK(std::isfinite(dd.LastSpeechProb()));
            CHECK(dd.LastSpeechProb() >= 0.0f && dd.LastSpeechProb() <= 1.0f);
        }

        // 3. NaN-free gain: pure noise (deterministic LCG, amplitude 0.01) is attenuated by >= 6 dB RMS
        // after 1 s of warm-up (physical settling time for spectral noise PSD tracking and smoothing).
        {
            rc::MicDenoiseDd dd;
            uint32_t rng = 0x12345678u;
            std::array<float, kFrame> frame{};
            for (int f = 0; f < kFramesPerSec; ++f) {
                for (int i = 0; i < kFrame; ++i) {
                    frame[static_cast<std::size_t>(i)] = nextLcgNoise(rng, 0.01f);
                }
                dd.Process(frame.data());
                for (float s : frame) CHECK(std::isfinite(s));
            }
            double inSq = 0.0;
            double outSq = 0.0;
            constexpr int kEvalFrames = 50;  // 0.5 s measurement window after 1 s warm-up
            for (int f = 0; f < kEvalFrames; ++f) {
                for (int i = 0; i < kFrame; ++i) {
                    const float x = nextLcgNoise(rng, 0.01f);
                    frame[static_cast<std::size_t>(i)] = x;
                    inSq += static_cast<double>(x) * static_cast<double>(x);
                }
                dd.Process(frame.data());
                for (int i = 0; i < kFrame; ++i) {
                    const float y = frame[static_cast<std::size_t>(i)];
                    CHECK(std::isfinite(y));
                    outSq += static_cast<double>(y) * static_cast<double>(y);
                }
            }
            const double inRms = std::sqrt(inSq / static_cast<double>(kEvalFrames * kFrame));
            const double outRms = std::sqrt(outSq / static_cast<double>(kEvalFrames * kFrame));
            const double attenDb = 20.0 * std::log10(inRms / std::max(outRms, 1e-12));
            CHECK(attenDb >= 6.0);
            CHECK(std::isfinite(dd.LastMeanGainDb()));
            CHECK(dd.LastMeanGainDb() <= -6.0f);
        }

        // 4. Speech preservation: 1 kHz tone (amplitude 0.2) + LCG noise (amplitude 0.01).
        // After 1 s noise warm-up + 0.5 s tone settling (5 ms OLA latency + DD alpha=0.98 convergence),
        // output retains >= 90% of clean tone RMS and improves SNR by >= 3 dB over raw input.
        {
            rc::MicDenoiseDd dd;
            uint32_t rng = 0x87654321u;
            std::array<float, kFrame> frame{};

            for (int f = 0; f < kFramesPerSec; ++f) {
                for (int i = 0; i < kFrame; ++i) {
                    frame[static_cast<std::size_t>(i)] = nextLcgNoise(rng, 0.01f);
                }
                dd.Process(frame.data());
            }

            constexpr double kTwoPi = 6.28318530717958647692;
            constexpr double kToneFreq = 1000.0;
            constexpr double kSampleRate = 48000.0;
            constexpr float kToneAmp = 0.2f;
            constexpr int kSettleFrames = 50;  // 0.5 s for DD a-priori SNR to settle on speech
            constexpr int kEvalFrames = 50;    // 0.5 s measurement window

            int sampleIdx = 0;
            for (int f = 0; f < kSettleFrames; ++f) {
                for (int i = 0; i < kFrame; ++i, ++sampleIdx) {
                    const float tone = kToneAmp * static_cast<float>(std::sin(
                                                      kTwoPi * kToneFreq * static_cast<double>(sampleIdx) / kSampleRate));
                    frame[static_cast<std::size_t>(i)] = tone + nextLcgNoise(rng, 0.01f);
                }
                dd.Process(frame.data());
            }

            // Align clean tone reference by the exact 240-sample (5 ms) 50% OLA latency.
            constexpr int kOlaDelay = rc::MicDenoiseDd::kHopSize;
            double cleanSq = 0.0;
            double rawNoiseSq = 0.0;
            double outSq = 0.0;
            double outErrSq = 0.0;
            for (int f = 0; f < kEvalFrames; ++f) {
                std::array<float, kFrame> delayedClean{};
                for (int i = 0; i < kFrame; ++i, ++sampleIdx) {
                    const float tone = kToneAmp * static_cast<float>(std::sin(
                                                      kTwoPi * kToneFreq * static_cast<double>(sampleIdx) / kSampleRate));
                    const float refTone = kToneAmp * static_cast<float>(std::sin(
                                                         kTwoPi * kToneFreq * static_cast<double>(sampleIdx - kOlaDelay) / kSampleRate));
                    const float noise = nextLcgNoise(rng, 0.01f);
                    delayedClean[static_cast<std::size_t>(i)] = refTone;
                    frame[static_cast<std::size_t>(i)] = tone + noise;
                    cleanSq += static_cast<double>(refTone) * static_cast<double>(refTone);
                    rawNoiseSq += static_cast<double>(noise) * static_cast<double>(noise);
                }
                dd.Process(frame.data());
                for (int i = 0; i < kFrame; ++i) {
                    const float y = frame[static_cast<std::size_t>(i)];
                    CHECK(std::isfinite(y));
                    const double err = static_cast<double>(y) - static_cast<double>(delayedClean[static_cast<std::size_t>(i)]);
                    outSq += static_cast<double>(y) * static_cast<double>(y);
                    outErrSq += err * err;
                }
            }
            const double cleanRms = std::sqrt(cleanSq / static_cast<double>(kEvalFrames * kFrame));
            const double outRms = std::sqrt(outSq / static_cast<double>(kEvalFrames * kFrame));
            const double inSnrDb = 10.0 * std::log10(cleanSq / std::max(rawNoiseSq, 1e-12));
            const double outSnrDb = 10.0 * std::log10(cleanSq / std::max(outErrSq, 1e-12));
            CHECK(outRms >= 0.90 * cleanRms);
            CHECK(outSnrDb >= inSnrDb + 3.0);
        }

        // 5. Determinism: two fresh MicDenoiseDd instances fed the identical 1 s signal
        // produce bit-identical output arrays (0 ULP tolerance).
        {
            rc::MicDenoiseDd a;
            rc::MicDenoiseDd b;
            uint32_t rng = 0xCAFEBABEu;
            std::vector<float> outA(static_cast<std::size_t>(kFramesPerSec * kFrame));
            std::vector<float> outB(static_cast<std::size_t>(kFramesPerSec * kFrame));
            for (int f = 0; f < kFramesPerSec; ++f) {
                std::array<float, kFrame> frameA{};
                std::array<float, kFrame> frameB{};
                for (int i = 0; i < kFrame; ++i) {
                    const float x = nextLcgNoise(rng, 0.05f);
                    frameA[static_cast<std::size_t>(i)] = x;
                    frameB[static_cast<std::size_t>(i)] = x;
                }
                a.Process(frameA.data());
                b.Process(frameB.data());
                for (int i = 0; i < kFrame; ++i) {
                    const std::size_t pos = static_cast<std::size_t>(f * kFrame + i);
                    outA[pos] = frameA[static_cast<std::size_t>(i)];
                    outB[pos] = frameB[static_cast<std::size_t>(i)];
                }
            }
            CHECK(outA == outB);
        }

        // 6. Reset(): Process(), Reset(), Process() with the same input matches a fresh instance's
        // first frame within 1e-6 (proves no state leak across Reset()).
        {
            rc::MicDenoiseDd fresh;
            rc::MicDenoiseDd reused;
            uint32_t rng = 0x0BADF00Du;
            std::array<float, kFrame> warmup{};
            for (int f = 0; f < 25; ++f) {
                for (int i = 0; i < kFrame; ++i) {
                    warmup[static_cast<std::size_t>(i)] = nextLcgNoise(rng, 0.1f);
                }
                reused.Process(warmup.data());
            }
            reused.Reset();

            std::array<float, kFrame> firstFresh{};
            std::array<float, kFrame> firstReused{};
            for (int i = 0; i < kFrame; ++i) {
                const float x = nextLcgNoise(rng, 0.05f);
                firstFresh[static_cast<std::size_t>(i)] = x;
                firstReused[static_cast<std::size_t>(i)] = x;
            }
            fresh.Process(firstFresh.data());
            reused.Process(firstReused.data());
            for (int i = 0; i < kFrame; ++i) {
                const float diff = std::fabs(firstFresh[static_cast<std::size_t>(i)] -
                                             firstReused[static_cast<std::size_t>(i)]);
                CHECK(diff <= 1e-6f);
            }
        }

        // 7. Old path untouched / PC-build compile check: rc/mic_denoise.h compiles warning-free
        // on PC without touching Android-only ApplySpectralSubtraction, and passes checks 1-6 above.
        std::printf("mic_denoise_dd: ok\n");

        // AudioResampler offline quality & safety suite (44.1k <-> 48k, 1:1 bypass, streaming)
        {
            auto require = [](bool cond, const char* msg) {
                if (!cond) {
                    std::fprintf(stderr, "audio_resampler test failed: %s\n", msg);
                    std::abort();
                }
            };
            constexpr double kPi = 3.14159265358979323846;

            auto measureSine = [&](const std::vector<float>& y, double freqHz, double fs, size_t skip,
                                   double& outAmpDb, double& outSnrDb) {
                const size_t n = y.size() - 2 * skip;
                double sc = 0.0, ss = 0.0, cc = 0.0, sn = 0.0, cs = 0.0;
                const double w = 2.0 * kPi * freqHz / fs;
                for (size_t i = 0; i < n; ++i) {
                    const double v = y[skip + i];
                    const double c = std::cos(w * double(i));
                    const double s = std::sin(w * double(i));
                    sc += v * c;
                    ss += v * s;
                    cc += c * c;
                    sn += s * s;
                    cs += c * s;
                }
                const double det = cc * sn - cs * cs;
                const double a = (sc * sn - ss * cs) / det;
                const double b = (cc * ss - cs * sc) / det;
                const double amp = std::hypot(a, b);
                double sig2 = 0.0, err2 = 0.0;
                for (size_t i = 0; i < n; ++i) {
                    const double v = y[skip + i];
                    const double est = a * std::cos(w * double(i)) + b * std::sin(w * double(i));
                    sig2 += est * est;
                    const double e = v - est;
                    err2 += e * e;
                }
                outAmpDb = 20.0 * std::log10(std::max(amp, 1e-12));
                outSnrDb = 10.0 * std::log10(sig2 / std::max(err2, 1e-20));
            };

            // 1. 48k -> 48k 1:1 bit-exact passthrough (mono, stereo, PullMono)
            {
                rc::AudioResampler rsMono(48000, 48000, 1);
                require(rsMono.IsBypass(), "48k->48k mono should be bypass");
                std::vector<float> in(960);
                for (size_t i = 0; i < in.size(); ++i) in[i] = float(std::sin(0.13 * double(i)) * 0.75);
                std::vector<float> out(in.size(), 0.f);
                const size_t n = rsMono.ProcessMono(in.data(), in.size(), out.data(), out.size());
                require(n == in.size(), "1:1 mono count mismatch");
                require(std::memcmp(in.data(), out.data(), in.size() * sizeof(float)) == 0,
                        "1:1 mono must be bit-exact");

                rc::AudioResampler rsStereo(48000, 48000, 2);
                require(rsStereo.IsBypass(), "48k->48k stereo should be bypass");
                std::vector<float> inS(480 * 2);
                for (size_t i = 0; i < inS.size(); ++i) inS[i] = float(std::cos(0.07 * double(i)) * 0.5);
                std::vector<float> outS(inS.size(), 0.f);
                const size_t ns = rsStereo.ProcessStereo(inS.data(), 480, outS.data(), 480);
                require(ns == 480, "1:1 stereo count mismatch");
                require(std::memcmp(inS.data(), outS.data(), inS.size() * sizeof(float)) == 0,
                        "1:1 stereo must be bit-exact");

                rc::AudioResampler rsPull(48000, 48000, 1);
                size_t idx = 0;
                for (size_t i = 0; i < in.size(); ++i) {
                    const float y = rsPull.PullMono([&]() { return in[idx++]; });
                    require(std::memcmp(&y, &in[i], sizeof(float)) == 0, "1:1 PullMono must be bit-exact");
                }
            }

            // 2. Pure sine sweep 44.1k -> 48k (passband flatness + THD+N/SNR) + stopband anti-aliasing
            {
                const double freqs[] = {100.0, 1000.0, 5000.0, 10000.0, 15000.0, 18000.0};
                for (double f : freqs) {
                    const size_t nIn = 22050;  // 0.5 s @ 44.1 kHz
                    std::vector<float> in(nIn);
                    for (size_t i = 0; i < nIn; ++i) {
                        in[i] = float(std::sin(2.0 * kPi * f * double(i) / 44100.0));
                    }
                    rc::AudioResampler rs(44100, 48000, 1);
                    std::vector<float> out(rs.MaxOutputFrames(nIn));
                    const size_t nOut = rs.ProcessMono(in.data(), nIn, out.data(), out.size());
                    out.resize(nOut);
                    double ampDb = 0.0, snrDb = 0.0;
                    measureSine(out, f, 48000.0, 256, ampDb, snrDb);
                    require(std::abs(ampDb) <= 0.25, "44.1k->48k passband amplitude error > 0.25 dB");
                    require(snrDb >= 65.0, "44.1k->48k THD+N/SNR < 65 dB");
                }

                // 48k -> 44.1k stopband anti-aliasing (23 kHz input -> >= 40 dB attenuation)
                {
                    const size_t nIn = 24000;
                    std::vector<float> in(nIn);
                    for (size_t i = 0; i < nIn; ++i) {
                        in[i] = float(std::sin(2.0 * kPi * 23000.0 * double(i) / 48000.0));
                    }
                    rc::AudioResampler rs(48000, 44100, 1);
                    std::vector<float> out(rs.MaxOutputFrames(nIn));
                    const size_t nOut = rs.ProcessMono(in.data(), nIn, out.data(), out.size());
                    double rms = 0.0;
                    for (size_t i = 256; i + 256 < nOut; ++i) rms += double(out[i]) * double(out[i]);
                    rms = std::sqrt(rms / double(nOut - 512));
                    const double attenDb = -20.0 * std::log10(std::max(rms / 0.70710678, 1e-12));
                    require(attenDb >= 40.0, "48k->44.1k 23 kHz stopband attenuation < 40 dB");
                }

                // PullMono 48k -> 44.1k 1 kHz sine check
                {
                    rc::AudioResampler pullRs(48000, 44100, 1);
                    size_t pIdx = 0;
                    std::vector<float> pullOut(22050);
                    for (size_t i = 0; i < pullOut.size(); ++i) {
                        pullOut[i] = pullRs.PullMono([&]() -> float {
                            return float(std::sin(2.0 * kPi * 1000.0 * double(pIdx++) / 48000.0));
                        });
                    }
                    double ampDb = 0.0, snrDb = 0.0;
                    measureSine(pullOut, 1000.0, 44100.0, 256, ampDb, snrDb);
                    require(std::abs(ampDb) <= 0.05, "PullMono 48k->44.1k amp error > 0.05 dB");
                    require(snrDb >= 70.0, "PullMono 48k->44.1k SNR < 70 dB");
                }
            }

            // 3. Phase continuity & boundary burst alignment (480, 192, 96, 1) vs single-shot
            {
                const size_t nIn = 4410;  // 100 ms @ 44.1 kHz
                std::vector<float> in(nIn);
                for (size_t i = 0; i < nIn; ++i) {
                    in[i] = float(std::sin(2.0 * kPi * 1000.0 * double(i) / 44100.0));
                }
                rc::AudioResampler ref(44100, 48000, 1);
                std::vector<float> refOut(ref.MaxOutputFrames(nIn));
                const size_t refN = ref.ProcessMono(in.data(), nIn, refOut.data(), refOut.size());
                refOut.resize(refN);
                require(refN >= 4799 && refN <= 4801, "44.1k->48k 100 ms output count out of range");

                const size_t bursts[] = {480, 192, 96, 1};
                for (size_t b : bursts) {
                    rc::AudioResampler rs(44100, 48000, 1);
                    std::vector<float> chunkOut;
                    std::vector<float> tmp(rs.MaxOutputFrames(b));
                    for (size_t off = 0; off < nIn; off += b) {
                        const size_t cnt = std::min(b, nIn - off);
                        const size_t got = rs.ProcessMono(in.data() + off, cnt, tmp.data(), tmp.size());
                        chunkOut.insert(chunkOut.end(), tmp.begin(), tmp.begin() + got);
                    }
                    require(chunkOut.size() == refOut.size(), "chunked output length mismatch");
                    require(std::memcmp(chunkOut.data(), refOut.data(), refOut.size() * sizeof(float)) == 0,
                            "chunked output must be bit-identical to single-shot");
                    // 1st/2nd difference check for 1 kHz @ 48 kHz (theoretical max: D1=0.1309, D2=0.0171)
                    for (size_t i = 100; i + 2 < chunkOut.size(); ++i) {
                        const float d1 = std::abs(chunkOut[i + 1] - chunkOut[i]);
                        const float d2 = std::abs(chunkOut[i + 2] - 2.f * chunkOut[i + 1] + chunkOut[i]);
                        require(d1 < 0.14f, "phase discontinuity: 1st diff spike");
                        require(d2 < 0.025f, "phase discontinuity: 2nd diff spike");
                    }
                }
            }

            // 4. Silence in -> silence out, NaN/Inf safety, DC transparency
            {
                rc::AudioResampler rs(44100, 48000, 1);
                std::vector<float> zeros(4410, 0.f);
                std::vector<float> out(rs.MaxOutputFrames(zeros.size()), 1.f);
                const size_t n = rs.ProcessMono(zeros.data(), zeros.size(), out.data(), out.size());
                for (size_t i = 0; i < n; ++i) require(out[i] == 0.f, "silence in must produce silence out");

                std::vector<float> dirty(480, 0.1f);
                dirty[10] = std::numeric_limits<float>::quiet_NaN();
                dirty[20] = std::numeric_limits<float>::infinity();
                dirty[30] = -std::numeric_limits<float>::infinity();
                const size_t nd = rs.ProcessMono(dirty.data(), dirty.size(), out.data(), out.size());
                for (size_t i = 0; i < nd; ++i) require(std::isfinite(out[i]), "output must be finite");

                rc::AudioResampler dcRs(44100, 48000, 2);
                std::vector<float> dcIn(4410 * 2, 0.5f);
                std::vector<float> dcOut(dcRs.MaxOutputFrames(4410) * 2);
                const size_t nDc = dcRs.ProcessStereo(dcIn.data(), 4410, dcOut.data(), dcOut.size() / 2);
                for (size_t i = 64; i + 64 < nDc; ++i) {
                    require(std::abs(dcOut[i * 2] - 0.5f) < 1e-5f, "stereo L DC error > 1e-5");
                    require(std::abs(dcOut[i * 2 + 1] - 0.5f) < 1e-5f, "stereo R DC error > 1e-5");
                }
            }

            // 5. Determinism (two instances bit-identical) & Reset state cleanliness
            {
                const size_t nIn = 4410;
                std::vector<float> in(nIn);
                for (size_t i = 0; i < nIn; ++i) {
                    in[i] = float(std::sin(2.0 * kPi * 1234.5 * double(i) / 44100.0));
                }
                rc::AudioResampler a(44100, 48000, 1);
                rc::AudioResampler b(44100, 48000, 1);
                std::vector<float> outA(a.MaxOutputFrames(nIn)), outB(b.MaxOutputFrames(nIn));
                const size_t nA = a.ProcessMono(in.data(), nIn, outA.data(), outA.size());
                const size_t nB = b.ProcessMono(in.data(), nIn, outB.data(), outB.size());
                require(nA == nB && std::memcmp(outA.data(), outB.data(), nA * sizeof(float)) == 0,
                        "two fresh instances must be bit-identical");

                std::vector<float> noise(1000, 0.9f);
                std::vector<float> tmp(b.MaxOutputFrames(noise.size()));
                b.ProcessMono(noise.data(), noise.size(), tmp.data(), tmp.size());
                b.Reset();
                std::vector<float> outB2(b.MaxOutputFrames(nIn));
                const size_t nB2 = b.ProcessMono(in.data(), nIn, outB2.data(), outB2.size());
                require(nB2 == nA && std::memcmp(outA.data(), outB2.data(), nA * sizeof(float)) == 0,
                        "Reset() must eliminate all prior state");
            }

            std::printf("audio_resampler: ok\n");
        }
    }

    // JitterBuffer smooth fractional-rate drift correction tests
    {
        constexpr int kRate = 48000;
        constexpr int kCh = 2;
        constexpr int kTargetMs = 18;
        constexpr int kMaxMs = 120;
        constexpr int kTargetFrames = kRate * kTargetMs / 1000;  // 864
        constexpr int kDeadband = kTargetFrames / 6;             // 144 (3 ms)
        constexpr int kPopFrames = 480;                          // 10 ms
        constexpr int kBlocks = 500;                             // 5 s
        constexpr double kPi = 3.14159265358979323846;

        auto makeSine = [](int startSample, int frames) {
            std::vector<int16_t> buf(size_t(frames) * size_t(kCh));
            for (int i = 0; i < frames; ++i) {
                const double phase = 2.0 * kPi * 1000.0 * double(startSample + i) / double(kRate);
                const int16_t s = int16_t(std::lround(16384.0 * std::sin(phase)));
                buf[size_t(i) * size_t(kCh)] = s;
                buf[size_t(i) * size_t(kCh) + 1] = s;
            }
            return buf;
        };

        auto maxFirstDiff = [](const std::vector<int16_t>& v) {
            int m = 0;
            const size_t n = v.size() / size_t(kCh);
            for (size_t i = 1; i < n; ++i) {
                const int d = std::abs(int(v[i * size_t(kCh)]) - int(v[(i - 1) * size_t(kCh)]));
                if (d > m) m = d;
            }
            return m;
        };

        auto maxSecondDiff = [](const std::vector<int16_t>& v) {
            int m = 0;
            const size_t n = v.size() / size_t(kCh);
            for (size_t i = 2; i < n; ++i) {
                const int d2 = std::abs(int(v[i * size_t(kCh)]) - 2 * int(v[(i - 1) * size_t(kCh)]) +
                                        int(v[(i - 2) * size_t(kCh)]));
                if (d2 > m) m = d2;
            }
            return m;
        };

        const auto refSine = makeSine(0, 480);
        const int sineMaxD1 = maxFirstDiff(refSine);   // ~2139 for a 1 kHz sine at 48 kHz
        const int sineMaxD2 = maxSecondDiff(refSine);  // ~281
        CHECK(sineMaxD1 > 2000 && sineMaxD1 < 2200);
        CHECK(sineMaxD2 > 250 && sineMaxD2 < 320);

        // 1. Zero mismatch: smooth mode must be bit-identical to the legacy path.
        {
            rc::JitterBuffer legacy, smooth;
            legacy.Configure(kCh, kRate, 30, 150);
            smooth.Configure(kCh, kRate, 30, 150);
            smooth.SetDriftSmooth(true);
            std::vector<int16_t> outL, outS;
            std::vector<int16_t> blkL(size_t(kPopFrames) * size_t(kCh));
            std::vector<int16_t> blkS(size_t(kPopFrames) * size_t(kCh));
            int pos = 0;
            for (int b = 0; b < kBlocks; ++b) {
                const auto in = makeSine(pos, kPopFrames);
                pos += kPopFrames;
                legacy.Push(in.data(), kPopFrames);
                smooth.Push(in.data(), kPopFrames);
                const int rL = legacy.Pop(blkL.data(), kPopFrames);
                const int rS = smooth.Pop(blkS.data(), kPopFrames);
                CHECK(rL == rS);
                outL.insert(outL.end(), blkL.begin(), blkL.end());
                outS.insert(outS.end(), blkS.begin(), blkS.end());
            }
            CHECK(outL == outS);
        }

        // 2, 3, 4. Click metrics and convergence for a producer that runs fast (481/480)
        // and slow (479/480) against a 480-frame consumer.
        auto testMismatch = [&](int pushFrames, const char* tag) {
            rc::JitterBuffer legacy, smooth;
            legacy.Configure(kCh, kRate, kTargetMs, kMaxMs);
            smooth.Configure(kCh, kRate, kTargetMs, kMaxMs);
            smooth.SetDriftSmooth(true);

            int pos = 0;
            const int prePrime = kTargetFrames - pushFrames;
            if (prePrime > 0) {
                const auto p = makeSine(pos, prePrime);
                pos += prePrime;
                legacy.Push(p.data(), prePrime);
                smooth.Push(p.data(), prePrime);
            }

            std::vector<int16_t> outL, outS;
            std::vector<int16_t> blkL(size_t(kPopFrames) * size_t(kCh));
            std::vector<int16_t> blkS(size_t(kPopFrames) * size_t(kCh));
            int maxAbsErrLast2s = 0;
            for (int b = 0; b < kBlocks; ++b) {
                const auto in = makeSine(pos, pushFrames);
                pos += pushFrames;
                legacy.Push(in.data(), pushFrames);
                smooth.Push(in.data(), pushFrames);
                if (b >= kBlocks - 200) {
                    const int targetFrames = smooth.TargetMs() * kRate / 1000;
                    const int err = std::abs(smooth.BufferedFrames() - targetFrames);
                    if (err > maxAbsErrLast2s) maxAbsErrLast2s = err;
                }
                const int rL = legacy.Pop(blkL.data(), kPopFrames);
                const int rS = smooth.Pop(blkS.data(), kPopFrames);
                CHECK(rL == kPopFrames);
                CHECK(rS == kPopFrames);
                outL.insert(outL.end(), blkL.begin(), blkL.end());
                outS.insert(outS.end(), blkS.begin(), blkS.end());
            }

            const int legD1 = maxFirstDiff(outL);
            const int smoD1 = maxFirstDiff(outS);
            const int legD2 = maxSecondDiff(outL);
            const int smoD2 = maxSecondDiff(outS);
            std::printf(
                "jitter_drift %s: legD1=%d (%.2fx) smoD1=%d (%.2fx) legD2=%d (%.2fx) smoD2=%d (%.2fx) last2sErr=%d\n",
                tag, legD1, double(legD1) / double(sineMaxD1), smoD1, double(smoD1) / double(sineMaxD1), legD2,
                double(legD2) / double(sineMaxD2), smoD2, double(smoD2) / double(sineMaxD2), maxAbsErrLast2s);
            // A one-sample skip/hold is a click: it shows up as a spike in the second
            // difference. Smooth mode must stay inside the signal's own second difference.
            CHECK(smoD1 <= sineMaxD1 * 3 / 2);
            CHECK(smoD2 <= sineMaxD2 * 3 / 2);
            CHECK(legD2 > sineMaxD2 * 4);
            if (pushFrames > kPopFrames) {
                CHECK(legD1 > sineMaxD1 * 18 / 10);
            }
            // Convergence inside the dead band plus 1 ms of proportional steady-state offset.
            CHECK(maxAbsErrLast2s <= kDeadband + 48);
        };
        testMismatch(481, "push481_pop480");
        testMismatch(479, "push479_pop480");

        // 5. Slew bound: a 10 ms (480 frame) step excess must be corrected back inside the
        // dead band without overshooting through it more than once.
        {
            rc::JitterBuffer jb;
            jb.Configure(kCh, kRate, 30, 150);  // target = 1440 frames, deadband = 240
            jb.SetDriftSmooth(true);
            int pos = 0;
            const auto init = makeSine(pos, 1920);
            pos += 1920;
            jb.Push(init.data(), 1920);

            std::vector<int16_t> blk(size_t(kPopFrames) * size_t(kCh));
            int totalPushed = 0;
            int totalPopped = 0;
            int crossings = 0;
            int prevSide = 1;
            for (int b = 0; b < 400; ++b) {
                const int errBefore = jb.BufferedFrames() - (jb.TargetMs() * kRate / 1000);
                const int side = (errBefore > 240) ? 1 : (errBefore < -240 ? -1 : 0);
                if (side != 0 && prevSide != 0 && side != prevSide) ++crossings;
                if (side != 0) prevSide = side;

                const int r = jb.Pop(blk.data(), kPopFrames);
                CHECK(r == kPopFrames);
                totalPopped += r;

                const auto in = makeSine(pos, kPopFrames);
                pos += kPopFrames;
                jb.Push(in.data(), kPopFrames);
                totalPushed += kPopFrames;
            }
            const int endErr = jb.BufferedFrames() - (jb.TargetMs() * kRate / 1000);
            CHECK(std::abs(endErr) <= 240);
            const int consumed = totalPushed + (1920 - jb.BufferedFrames());
            CHECK(std::abs(consumed - totalPopped) * 100 < totalPopped);
            CHECK(crossings <= 2);
        }

        // 6. Underrun behaviour is unchanged in smooth mode.
        {
            rc::JitterBuffer jb;
            jb.Configure(kCh, kRate, 20, 150);  // target = 960 frames
            jb.SetDriftSmooth(true);
            const auto init = makeSine(0, 1000);
            jb.Push(init.data(), 1000);
            std::vector<int16_t> blk(size_t(kPopFrames) * size_t(kCh), 1234);
            CHECK(jb.Pop(blk.data(), kPopFrames) == kPopFrames);
            CHECK(jb.Pop(blk.data(), kPopFrames) == kPopFrames);
            const int remBeforeUnderrun = jb.BufferedFrames();
            CHECK(remBeforeUnderrun > 0 && remBeforeUnderrun < kPopFrames);
            const int realShort = jb.Pop(blk.data(), kPopFrames);
            CHECK(realShort >= remBeforeUnderrun && realShort <= remBeforeUnderrun + 2);
            CHECK(realShort < kPopFrames);
            for (int i = realShort * kCh; i < kPopFrames * kCh; ++i) {
                CHECK(blk[size_t(i)] == 0);
            }
            std::fill(blk.begin(), blk.end(), int16_t(777));
            CHECK(jb.Pop(blk.data(), kPopFrames) == 0);
            for (int16_t s : blk) CHECK(s == 0);
            CHECK(jb.TargetMs() == 40);  // grew by 20 ms, exactly like the legacy path
        }

        // 7. Determinism and no state leak across Clear().
        {
            auto runScript = [&](rc::JitterBuffer& jb) {
                std::vector<int16_t> out;
                std::vector<int16_t> blk(size_t(kPopFrames) * size_t(kCh));
                int pos = 0;
                const auto prime = makeSine(pos, kTargetFrames - 481);
                pos += kTargetFrames - 481;
                jb.Push(prime.data(), int(prime.size()) / kCh);
                for (int b = 0; b < 300; ++b) {
                    const auto in = makeSine(pos, 481);
                    pos += 481;
                    jb.Push(in.data(), 481);
                    jb.Pop(blk.data(), kPopFrames);
                    out.insert(out.end(), blk.begin(), blk.end());
                }
                return out;
            };
            rc::JitterBuffer a, b;
            a.Configure(kCh, kRate, kTargetMs, kMaxMs);
            a.SetDriftSmooth(true);
            b.Configure(kCh, kRate, kTargetMs, kMaxMs);
            b.SetDriftSmooth(true);
            const auto outA = runScript(a);
            const auto outB = runScript(b);
            CHECK(outA == outB);
            a.Clear();
            const auto outAfterClear = runScript(a);
            CHECK(outA == outAfterClear);
        }

        // 8. Guard rails: null / non-positive frames / unconfigured / target 0.
        {
            rc::JitterBuffer jb;
            jb.SetDriftSmooth(true);
            std::vector<int16_t> blk(16, 42);
            CHECK(jb.Pop(nullptr, 10) == 0);
            CHECK(jb.Pop(blk.data(), 0) == 0);
            CHECK(jb.Pop(blk.data(), -5) == 0);
            CHECK(jb.Pop(blk.data(), 8) == 0);
            for (int16_t s : blk) CHECK(s == 0);

            jb.Configure(kCh, kRate, 0, 100);
            CHECK(jb.TargetMs() == 0);
            const auto in = makeSine(0, 480);
            jb.Push(in.data(), 480);
            std::vector<int16_t> out(480 * kCh, 0);
            CHECK(jb.Pop(out.data(), 480) == 480);
            CHECK(out == in);

            jb.Configure(0, kRate, 20, 100);
            CHECK(jb.Pop(out.data(), 10) == 0);
        }

        std::printf("jitter_drift_smooth: ok\n");
    }

    // Mic redundancy: a lost frame recovered from its redundant copy must decode to
    // exactly the PCM the original packet would have produced. That is the whole point
    // of paying twice the uplink: no concealing, no guesswork.
    {
        constexpr int kRateM = 48000;
        constexpr int kFrameM = 480;
        constexpr int kFramesM = 12;
        constexpr int kLostM = 7;

        rc::AudioEncoder mEnc;
        CHECK(mEnc.Init(kRateM, 1, 48000, true));
        std::vector<std::vector<uint8_t>> packets = std::vector<std::vector<uint8_t>>(static_cast<size_t>(kFramesM));
        std::vector<int16_t> frame(static_cast<size_t>(kFrameM), 0);
        int encoded = 0;
        for (int f = 0; f < kFramesM; ++f) {
            const double t0 = double(f * kFrameM) / double(kRateM);
            for (int i = 0; i < kFrameM; ++i) {
                const double t = t0 + double(i) / double(kRateM);
                const double env = 0.35 + 0.65 * std::fabs(std::sin(2.0 * 3.141592653589793 * 3.0 * t));
                const double s = (0.50 * std::sin(2.0 * 3.141592653589793 * 300.0 * t) +
                                  0.30 * std::sin(2.0 * 3.141592653589793 * 900.0 * t)) * env;
                frame[size_t(i)] = int16_t(std::lround(s * 11000.0));
            }
            packets[size_t(f)].resize(1000);
            const int n = mEnc.Encode(frame.data(), kFrameM, packets[size_t(f)].data(), 1000);
            CHECK(n > 0);
            if (n > 0) {
                packets[size_t(f)].resize(size_t(n));
                ++encoded;
            }
        }
        CHECK(encoded == kFramesM);

        // Reference: decode every packet in order, keep the frame that will "get lost".
        std::vector<int16_t> refLost(size_t(kFrameM), 0);
        int refOk = 0;
        {
            rc::AudioDecoder ref;
            CHECK(ref.Init(kRateM, 1));
            int16_t buf[kFrameM] = {};
            for (int f = 0; f < kFramesM; ++f) {
                const int n = ref.Decode(packets[size_t(f)].data(), int(packets[size_t(f)].size()), buf, kFrameM);
                CHECK(n == kFrameM);
                if (n == kFrameM) {
                    ++refOk;
                    if (f == kLostM) std::memcpy(refLost.data(), buf, sizeof(buf));
                }
            }
        }
        CHECK(refOk == kFramesM);

        // Cache the redundant copy of the lost frame, then play 0..kLost-1, recover,
        // and continue with the next packet.
        rc::MicRedundancyCache cache;
        rc::AudioPacketHeader rh{};
        rh.stream = uint8_t(rc::AudioStream::MicToPcRedundancy);
        rh.channels = 1;
        rh.frameSamples = kFrameM;
        rh.sequence = uint32_t(kLostM + 1);
        rh.timestampNs = 123456789;
        CHECK(cache.Store(rh, packets[size_t(kLostM)].data(), packets[size_t(kLostM)].size()));

        const uint8_t* cached = nullptr;
        uint16_t cachedSize = 0;
        CHECK(!cache.Take(uint32_t(kLostM + 99), &cached, &cachedSize));
        CHECK(cache.Take(rh.sequence, &cached, &cachedSize));
        CHECK(cached != nullptr);
        CHECK(cachedSize == packets[size_t(kLostM)].size());
        CHECK(std::memcmp(cached, packets[size_t(kLostM)].data(), cachedSize) == 0);
        // Lookups are idempotent: the slot is not consumed by a hit.
        const uint8_t* cachedAgain = nullptr;
        uint16_t cachedAgainSize = 0;
        CHECK(cache.Take(rh.sequence, &cachedAgain, &cachedAgainSize));
        CHECK(cachedAgain == cached && cachedAgainSize == cachedSize);
        // Oversized payloads are refused instead of being truncated.
        std::vector<uint8_t> tooBig(rc::MicRedundancyCache::kMaxPayload + 1, 0x5A);
        rc::AudioPacketHeader bh{};
        bh.sequence = 424242;
        bh.frameSamples = kFrameM;
        bh.channels = 1;
        CHECK(!cache.Store(bh, tooBig.data(), tooBig.size()));
        CHECK(!cache.Take(bh.sequence, &cached, &cachedSize));

        int16_t recLost[kFrameM] = {};
        int recoveredSamples = 0;
        {
            rc::AudioDecoder rec;
            CHECK(rec.Init(kRateM, 1));
            int16_t buf[kFrameM] = {};
            for (int f = 0; f < kLostM; ++f) {
                const int n = rec.Decode(packets[size_t(f)].data(), int(packets[size_t(f)].size()), buf, kFrameM);
                CHECK(n == kFrameM);
            }
            uint16_t takenSize = 0;
            const uint8_t* taken = nullptr;
            CHECK(cache.Take(rh.sequence, &taken, &takenSize));
            const int n = taken ? rec.Decode(taken, int(takenSize), recLost, kFrameM) : -1;
            CHECK(n == kFrameM);
            if (n == kFrameM) recoveredSamples = n;
            // Carry on with the packet that follows the loss, as MicPlayer does.
            const int nNext =
                rec.Decode(packets[size_t(kLostM + 1)].data(), int(packets[size_t(kLostM + 1)].size()), buf, kFrameM);
            CHECK(nNext == kFrameM);
        }
        CHECK(recoveredSamples == kFrameM);
        CHECK(std::memcmp(recLost, refLost.data(), sizeof(recLost)) == 0);

        // Clear() really forgets, so a stale copy can never be replayed after a restart.
        cache.Clear();
        CHECK(!cache.Take(rh.sequence, &cached, &cachedSize));

        std::printf("mic_redundancy: ok (recovered bit-exact over %d samples)\n", recoveredSamples);
    }

    {
        // Jitter buffer underrun fade: the hard cut to silence clicks twice, once where the
        // PCM drops to zero mid-buffer and again where it returns at full amplitude. With
        // the opt-in fade the drop is a raised cosine and the return starts from zero.
        auto iabs = [](int v) { return v < 0 ? -v : v; };
        constexpr int kRateU = 48000;
        constexpr int kTargetMsU = 20;
        constexpr int kTargetFramesU = kRateU * kTargetMsU / 1000;  // 960
        constexpr int kPopFramesU = kRateU * 30 / 1000;              // 1440
        constexpr int kFadeFramesU = kTargetFramesU / 4;             // 240 (5 ms)
        constexpr int16_t kAmpU = 24000;

        // Square wave with a 480-frame half period: no polarity flip lands inside a fade
        // window, so a faded frame's magnitude can only move because of the fade itself.
        std::vector<int16_t> sq(size_t(kTargetFramesU), 0);
        for (int i = 0; i < kTargetFramesU; i++) sq[size_t(i)] = ((i / 480) % 2 == 0) ? kAmpU : int16_t(-kAmpU);
        // Full-scale DC for the recovery: enough frames to clear the target the underrun
        // raised (20 ms -> 40 ms).
        std::vector<int16_t> sqAmp(size_t(kTargetFramesU * 3), kAmpU);

        // 1) Default path (fade off): hard cut, and this is the reference every fade
        //    assertion below is measured against.
        rc::JitterBuffer jbOff;
        jbOff.Configure(1, kRateU, kTargetMsU, 120);
        jbOff.Push(sq.data(), kTargetFramesU);
        std::vector<int16_t> ref(size_t(kPopFramesU), 0);
        const int cutOff = jbOff.Pop(ref.data(), kPopFramesU);
        // The legacy path repeats one frame each time the fill falls under half the target
        // (5 times here), so the buffer runs dry at 965 rather than at 960.
        CHECK(cutOff >= kTargetFramesU && cutOff < kPopFramesU);
        CHECK(iabs(ref[size_t(cutOff - 2)]) == kAmpU);
        CHECK(iabs(ref[size_t(cutOff - 1)]) == kAmpU);
        for (int i = cutOff; i < kPopFramesU; i++) CHECK(ref[size_t(i)] == 0);

        // 2) Fade on: identical up to the window, monotonic raised cosine inside it.
        rc::JitterBuffer jbOn;
        jbOn.Configure(1, kRateU, kTargetMsU, 120);
        jbOn.SetUnderrunFade(true);
        jbOn.Push(sq.data(), kTargetFramesU);
        std::vector<int16_t> outOn(size_t(kPopFramesU), 0);
        const int cutOn = jbOn.Pop(outOn.data(), kPopFramesU);
        CHECK(cutOn == cutOff);
        const int fadeStart = cutOn - kFadeFramesU;
        int firstDiff = -1;
        for (int k = 0; k < cutOn; k++) {
            if (outOn[size_t(k)] != ref[size_t(k)] && firstDiff < 0) firstDiff = k;
        }
        CHECK(firstDiff == fadeStart);
        for (int n = 1; n < kFadeFramesU; n++) {
            CHECK(iabs(outOn[size_t(fadeStart + n)]) <= iabs(outOn[size_t(fadeStart + n - 1)]));
        }
        CHECK(iabs(outOn[size_t(fadeStart)]) >= kAmpU * 95 / 100);
        CHECK(iabs(outOn[size_t(cutOn - 1)]) <= kAmpU / 50);
        for (int i = cutOn; i < kPopFramesU; i++) CHECK(outOn[size_t(i)] == 0);

        // 3) No step at the boundary: the largest sample-to-sample move around the cut is a
        //    small fraction of the full-scale step the old path produced here.
        int maxStepAtCut = 0;
        for (int k = fadeStart - 1; k <= cutOn + 1; k++) {
            const int d = iabs(int(outOn[size_t(k + 1)]) - int(outOn[size_t(k)]));
            if (d > maxStepAtCut) maxStepAtCut = d;
        }
        CHECK(maxStepAtCut <= kAmpU / 8);

        // 4) Fade-in on recovery: starts at zero, full amplitude by the end of the window.
        jbOn.Push(sqAmp.data(), int(sqAmp.size()));
        std::vector<int16_t> fadeIn(size_t(kFadeFramesU * 2), 0);
        const int fadeInReal = jbOn.Pop(fadeIn.data(), int(fadeIn.size()));
        CHECK(fadeInReal == int(fadeIn.size()));
        CHECK(iabs(fadeIn[0]) <= kAmpU / 50);
        CHECK(iabs(fadeIn[size_t(kFadeFramesU - 1)]) >= kAmpU * 9 / 10);
        for (int n = 1; n < kFadeFramesU; n++) {
            CHECK(iabs(fadeIn[size_t(n)]) >= iabs(fadeIn[size_t(n - 1)]));
        }
        CHECK(fadeIn[size_t(kFadeFramesU)] == kAmpU);

        // 5) Counters, and a mid-session Clear() owes a fade-in too (it re-primes from
        //    silence just like a recovery does).
        CHECK(jbOff.UnderrunCount() >= 1);
        CHECK(jbOn.UnderrunCount() >= 1);
        jbOn.Clear();
        jbOn.Push(sqAmp.data(), int(sqAmp.size()));
        std::vector<int16_t> afterClear(size_t(kFadeFramesU * 2), 0);
        CHECK(jbOn.Pop(afterClear.data(), int(afterClear.size())) == int(afterClear.size()));
        CHECK(iabs(afterClear[0]) <= kAmpU / 50);
        CHECK(iabs(afterClear[size_t(kFadeFramesU - 1)]) >= kAmpU * 9 / 10);

        // 6) Determinism: an independent instance reproduces the first one byte for byte.
        rc::JitterBuffer jbOn2;
        jbOn2.Configure(1, kRateU, kTargetMsU, 120);
        jbOn2.SetUnderrunFade(true);
        jbOn2.Push(sq.data(), kTargetFramesU);
        std::vector<int16_t> outOn2(size_t(kPopFramesU), 0);
        CHECK(jbOn2.Pop(outOn2.data(), kPopFramesU) == cutOn);
        CHECK(outOn2 == outOn);

        // 7) Multi-burst fade-in stays monotonic even if SetTargetMs shrinks mid-ramp.
        jbOn2.Push(sqAmp.data(), int(sqAmp.size()));
        std::vector<int16_t> burst1(96, 0), burst2(96, 0), burst3(96, 0);
        CHECK(jbOn2.Pop(burst1.data(), 96) == 96);
        jbOn2.SetTargetMs(8);  // shrinks ComputeFadeFrames from 240 to 96 mid-ramp
        CHECK(jbOn2.Pop(burst2.data(), 96) == 96);
        CHECK(jbOn2.Pop(burst3.data(), 96) == 96);
        std::vector<int16_t> stitched;
        stitched.insert(stitched.end(), burst1.begin(), burst1.end());
        stitched.insert(stitched.end(), burst2.begin(), burst2.end());
        stitched.insert(stitched.end(), burst3.begin(), burst3.end());
        for (size_t n = 1; n < size_t(kFadeFramesU); ++n) {
            CHECK(iabs(stitched[n]) >= iabs(stitched[n - 1]));
        }
        CHECK(stitched[size_t(kFadeFramesU)] == kAmpU);

        std::printf("underrun_fade: ok (cutAt=%d fadeOut=%d fadeIn=%d firstDiff=%d maxStepAtCut=%d)\n",
                    cutOn, kFadeFramesU, kFadeFramesU, firstDiff, maxStepAtCut);
    }

    // https_url.h: a bare "https://" has no host and must never pass the external-link gate.
    {
        CHECK(!rcs::RcIsHttpsUrlWithHost(std::string("https://")));
        CHECK(!rcs::RcIsHttpsUrlWithHost(L"https://"));
        CHECK(!rcs::RcIsHttpsUrlWithHost(std::string("HTTPS://")));
        CHECK(!rcs::RcIsHttpsUrlWithHost(L"HTTPS://"));
        CHECK(!rcs::RcIsHttpsUrlWithHost(std::string("https:///path")));
        CHECK(!rcs::RcIsHttpsUrlWithHost(L"https://?q=1"));
        CHECK(!rcs::RcIsHttpsUrlWithHost(std::string("http://example.com")));
        CHECK(rcs::RcIsHttpsUrlWithHost(std::string("https://example.com")));
        CHECK(rcs::RcIsHttpsUrlWithHost(L"HTTPS://example.com/a"));
        CHECK(rcs::RcIsInternalAppUrl(L"https://app.rincast/settings"));
        CHECK(!rcs::RcIsInternalAppUrl(L"https://app.rincast"));
        std::printf("https_url_boundary: ok\n");
    }

    TestPlayspaceOffsetMathAndHotkeyState();

    CoUninitialize();

    std::error_code ec;
    std::filesystem::remove_all(rcs::DataDir(), ec);
    if (g_failures) {
        std::printf("FAILED: %d check(s)\n", g_failures.load());
        return 1;
    }
    std::printf("ALL STREAMER TESTS PASSED\n");
    return 0;
}
