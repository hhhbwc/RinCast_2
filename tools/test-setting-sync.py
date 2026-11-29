"""Compile production settings methods with CPU-only stream/store stubs; never contacts a device."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys

sys.stdout.reconfigure(encoding="utf-8", errors="replace")

REPO = Path(__file__).resolve().parents[1]
CPP = (REPO / "pc/streamer/src/session/client_session.cpp").read_text(encoding="utf-8")
HEADER = (REPO / "pc/streamer/src/session/client_session.h").read_text(encoding="utf-8")
SETTINGS_HEADER = (REPO / "pc/streamer/src/settings.h").read_text(encoding="utf-8")
SETTINGS_CPP = (REPO / "pc/streamer/src/settings.cpp").read_text(encoding="utf-8")
HEADSET_CPP = (REPO / "headset/app/src/main/cpp/app/app.cpp").read_text(encoding="utf-8")


def block(source, signature):
    start = source.index(signature)
    opening = source.index("{", start)
    tokens = re.compile(r'"(?:\\.|[^"\\])*"|(?<![\w])\'(?:\\.|[^\'\\])*\'|//[^\n]*|/\*[\s\S]*?\*/|[{}]')
    depth = 0
    for match in tokens.finditer(source, opening):
        if match[0] == "{":
            depth += 1
        elif match[0] == "}":
            depth -= 1
            if depth == 0:
                return source[start:match.end()]
    raise AssertionError(signature)


PRELUDE = r'''
#include <nlohmann/json.hpp>
#include "json_field.h"
#include "rc/auto_tune.h"
#include "rc/settings_bounds.h"
#include "rc/stream_profile.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <functional>
#include <future>
#include <map>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>
using json = nlohmann::json;
using namespace rcs;
using namespace std::chrono_literals;
#define RC_LOGI(...) ((void)0)
#define RC_LOGW(...) (++errors)
namespace rc {
int64_t NowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
namespace msg { constexpr auto kUpdateSettings = "settings.update"; constexpr auto kNotice = "notice"; }
namespace synced {
constexpr auto kCodec="codec", kTenBit="tenBit", kAdaptiveBitrate="adaptiveBitrate", kDesktopFps="desktopFps", kStreamProfile="streamProfile";
constexpr const char* kAll[]={kCodec,kTenBit,kAdaptiveBitrate,kDesktopFps,kStreamProfile};
}
struct L7Autoscale { float Pct() { return 100.0f; } };
}
// __SESSION_SYNCED_KEYS__
struct ScopedCoInit {};
struct Settings {
    std::string codec="auto";
    bool tenBit=false, adaptiveBitrate=true, recordLogs=true;
    bool foveatedEncoding=true, streamAudio=true, micPassthrough=true, l7Autoscale=true;
    float foveaSize=0.0f, foveaPeriphery=0.0f;
    int desktopFps=60, streamProfile=1;
    std::map<std::string,std::string> syncedSettingOwners;
    json ToJson(bool) const { return {{"codec",codec},{"tenBit",tenBit},{"adaptiveBitrate",adaptiveBitrate},{"desktopFps",desktopFps},{"streamProfile",streamProfile},{"pcName","fixture"},{"foveatedEncoding",foveatedEncoding},{"foveaSize",foveaSize},{"foveaPeriphery",foveaPeriphery},{"streamAudio",streamAudio},{"micPassthrough",micPassthrough},{"syncedSettingOwners",syncedSettingOwners}}; }
};
struct SettingsStore {
    std::mutex mutex;
    Settings settings;
    static SettingsStore& Get() { static SettingsStore s; return s; }
    Settings Snapshot() { std::lock_guard lock(mutex); return settings; }
    void Update(const std::function<void(Settings&)>& f) { std::lock_guard lock(mutex); f(settings); }
};
struct App {
    static App& Get() { static App a; return a; }
    int pushUiCalls=0;
    void PushUi(const json&) { ++pushUiCalls; }
    json StateJson() { return {}; }
};
std::string SyncedKeyTitle(const std::string& key) { return key; }
std::string A82RateList(const std::vector<float>& rates) {
    std::string out;
    for (float rate : rates) { if (!out.empty()) out += '/'; out += std::to_string(int(rate + 0.5f)); }
    return out;
}
float EffectiveRefreshRate(float requested, const std::vector<float>& rates) {
    return rates.empty() || std::find(rates.begin(), rates.end(), requested) != rates.end() ? requested : rates.back();
}
struct FakeDesktop {
    struct Info { std::string id="monitor", name="Fixture monitor"; };
    struct Stats { double fps=0, mbps=0; };
    Info Monitor() { return {}; }
    Stats Stats() { return {}; }
};
struct HelloInfo { std::string deviceId="fixture", deviceName="Fixture", model="Model"; };
struct FakeAddress {
    std::string IpString() { return "127.0.0.1"; }
    bool IsLinkLocalV6() { return false; }
};
struct FakeConnection {
    struct Stats { double rttMs=2; };
    FakeAddress Remote() { return {}; }
    Stats Stats() { return {}; }
};
template<class T> std::string CodecName(T) { return "HEVC"; }
struct FakeVr {
    struct Config {
        int foveatedEyeWidth=100, foveatedEyeHeight=100;
        int codec=0, eyeWidth=2000, eyeHeight=2000, fps=72;
    };
    struct Stats {
        double fps=72, encodeMs=4, mbps=80, bitrateKbps=100000, clientLatencyMs=40, clientDecodeMs=8, qp=24;
        double gameFps=72, encFps=72, droppedFps=0, encWidth=2000, encHeight=2000;
    };
    Config config;
    Config Config() { return config; }
    Stats Stats() { return {}; }
    bool Paused() { return false; }
};
'''

CLASS = r'''
struct ClientSession {
    std::mutex m_mutex, m_queueMutex;
    std::condition_variable m_queueCv;
    std::deque<json> m_queue;
    std::thread m_worker;
    std::atomic<bool> m_closed{false};
    bool m_restartVr=false, m_restartDesktop=false;
    int64_t m_restartDueNs=0, m_lastSettingsRestartNs=0;
    uint64_t m_pcRevision=0;
    std::map<std::string,uint64_t> m_pcKeyRevisions;
    std::map<std::string,json> m_ownedSettings;
    std::map<std::string,int64_t> m_ownershipNoticeNs;
    rc::AutoTune m_autoTune;
    rc::L7Autoscale m_autoscale;
    ClientCaps m_caps;
    ClientStreamSettings m_settings;
    std::unique_ptr<FakeVr> m_vr=std::make_unique<FakeVr>();
    std::unique_ptr<FakeConnection> m_connection=std::make_unique<FakeConnection>();
    HelloInfo m_hello;
    bool m_remote=false, m_vpn=false, m_slowPath=false;
    std::string m_vrState="idle", m_vrProducer, m_vrApp;
    int64_t m_connectedAtNs=rc::NowNs();
    json m_clientStats=json::object();
    std::map<int,std::unique_ptr<FakeDesktop>> m_desktop;
    std::atomic<int> vrRestarts{0}, desktopRestarts{0}, handled{0}, errors{0}, hmdLogsClosed{0};
    ClientStreamSettings StreamSettings() { std::lock_guard lock(m_mutex); return m_settings; }
    void RestartVr() { ++vrRestarts; }
    void StopDesktop() {}
    void StartDesktop(const json&) { ++desktopRestarts; }
    void ApplyInputSetting(bool) {}
    void CloseHmdLogs() { ++hmdLogsClosed; }
    void SendServerInfo() {}
    void SendControl(const json&) {}
    void SendMonitors() {}
    void Enqueue(json);
    void ScheduleVideoRestart(bool,bool);
    void WorkerLoop();
    void ApplyClientInfo(const json&);
    void LoadPersistedPcOwnership();
    bool AdoptHeadsetOwnedSettings();
    void OwnSyncedSettings(const json&,const std::function<void()>&);
    json SyncedSettingsForUi();
    json OwnedSettingsJson(json* revisions=nullptr);
    json StatusJson();
    void OnSettingsChanged(const json&);
    void OnStreamProfileChanged();
    void RestartVideoForProfile(bool,bool);
    void BaselineRestartVideoForProfile();
    void HandleMessage(const json& m);
    void Start() { m_worker=std::thread([this]{WorkerLoop();}); }
    void Close() {
        { std::lock_guard lock(m_queueMutex); m_closed=true; }
        m_queueCv.notify_all();
        if(m_worker.joinable()) m_worker.join();
    }
    ~ClientSession() { Close(); }
};
'''

R3_PRELUDE = r'''
#include <nlohmann/json.hpp>
#include <cstdint>
#include <cstdio>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>
using json = nlohmann::json;
namespace rc { namespace msg { constexpr auto kUpdateSettings = "settings.update"; } }
struct HeadsetSettings {
    std::string codec="auto";
    bool tenBit=false, adaptiveBitrate=true, gazeFoveation=false;
    bool streamAudio=false, micPassthrough=false;
    int desktopFps=60;
    float foveaSize=0, foveaPeriphery=0, volume=1, micVolume=1;
};
struct StreamClient {
    enum class State { Connected, Disconnected };
    State state=State::Connected;
    std::vector<json> controls;
    State GetState() const { return state; }
    bool IsRemote() const { return false; }
    bool IsVpn() const { return false; }
    void SendControl(const json& m) { controls.push_back(m); }
    void SendAudio(const uint8_t*, size_t) {}
};
struct FakeAudio {
    bool running=false;
    int starts=0, stops=0;
    float volume=0;
    bool Start(bool) { if (!running) ++starts; running=true; return true; }
    void Stop() { if (running) ++stops; running=false; }
    bool Running() const { return running; }
    void SetVolume(float v) { volume=v; }
};
struct FakeMic {
    bool running=false;
    int starts=0, stops=0;
    float gain=0;
    template<class Sink> bool Start(Sink) { if (!running) ++starts; running=true; return true; }
    void Stop() { if (running) ++stops; running=false; }
    bool Running() const { return running; }
    void SetGain(float v) { gain=v; }
};
struct App {
    HeadsetSettings m_settings;
    StreamClient m_client;
    FakeAudio m_audio;
    FakeMic m_mic;
    std::map<std::string,uint64_t> m_appliedPcRevisions;
    bool m_micReleased=false;
    int saves=0;
    void SaveSettings() { ++saves; }
    void ApplyPcSettings(const json&);
    void ApplyAudioRuntimeFromSettings();
};
'''

R3_TESTS = r'''
void check(bool ok,const char* message) { if(!ok) throw std::runtime_error(message); }
int main() {
    try {
        App app;
        app.ApplyPcSettings({{"settings",{{"streamAudio",true},{"micPassthrough",true}}},
                             {"pcRevisions",{{"streamAudio",4},{"micPassthrough",5}}}});
        check(app.m_audio.running && app.m_mic.running,"PC enable did not start audio and mic runtime");
        check(app.m_audio.starts==1 && app.m_mic.starts==1,"initial runtime start was duplicated");
        check(app.m_client.controls.empty(),"ApplyPcSettings created a settings feedback loop");
        check(app.saves==1 && app.m_appliedPcRevisions["streamAudio"]==4 &&
                  app.m_appliedPcRevisions["micPassthrough"]==5,"PC settings/revisions were not saved");
        app.ApplyPcSettings({{"settings",{{"streamAudio",true},{"micPassthrough",true}}}});
        check(app.m_audio.starts==1 && app.m_mic.starts==1,"unchanged runtime settings restarted devices");
        app.ApplyPcSettings({{"settings",{{"streamAudio",false}}}});
        check(!app.m_audio.running && app.m_mic.running,"partial PC update did not change only audio runtime");
        app.ApplyPcSettings({{"settings",{{"micPassthrough",false}}}});
        check(!app.m_mic.running && app.m_audio.stops==1 && app.m_mic.stops==1,"PC disable did not stop runtime");
        app.m_client.state=StreamClient::State::Disconnected;
        app.ApplyPcSettings({{"settings",{{"streamAudio",true},{"micPassthrough",true}}}});
        check(!app.m_audio.running && !app.m_mic.running,"disconnected PC update started runtime");
        app.m_client.state=StreamClient::State::Connected;
        app.m_micReleased=true;
        app.ApplyPcSettings({{"settings",{{"streamAudio",true},{"micPassthrough",true}}}});
        check(app.m_audio.running && !app.m_mic.running,"background microphone release was not respected");
        app.m_micReleased=false;
        app.ApplyPcSettings({{"settings",{{"micPassthrough",true}}}});
        check(app.m_mic.running,"foreground PC update did not resume the microphone");
        check(app.m_client.controls.empty(),"runtime reconciliation sent settings back to the PC");
        std::puts(json{{"status","PASS"},{"r3AudioRuntime","PASS"},{"feedbackMessages",app.m_client.controls.size()},
                       {"saves",app.saves},{"kind","production headset methods; audio/mic/client stubbed"}}.dump(2).c_str());
        return 0;
    } catch(const std::exception& e) { std::fprintf(stderr,"FAIL: %s\n",e.what()); return 1; }
}
'''

TESTS = r'''
void check(bool ok,const char* message) { if(!ok) throw std::runtime_error(message); }
json report(ClientSession& s,json settings) {
    std::lock_guard lock(s.m_mutex);
    json revisions=json::object();
    for(auto key:kSessionSyncedKeys) if(settings.contains(key)) revisions[key]=s.m_pcKeyRevisions[key];
    return {{"type",rc::msg::kUpdateSettings},{"settings",settings},{"_pcRevisions",revisions}};
}
json ackReport(json settings,json acknowledgements) {
    return {{"type",rc::msg::kUpdateSettings},{"settings",settings},{"ackPcRevisions",acknowledgements}};
}
int main() {
try {
    ClientSession baseline;
    for(int i=0;i<20;++i) baseline.BaselineRestartVideoForProfile();
    check(baseline.vrRestarts==20,"baseline does not expose 20 restarts");
    {
        ClientSession race;
        race.OwnSyncedSettings({{"codec","hevc"}},[]{SettingsStore::Get().Update([](Settings& s){s.codec="hevc";});});
        const auto sentEarly=ackReport({{"codec","av1"}},{{"codec",0}});
        race.OwnSyncedSettings({{"codec","h264"}},[]{SettingsStore::Get().Update([](Settings& s){s.codec="h264";});});
        race.ApplyClientInfo(sentEarly);
        check(race.StreamSettings().codec=="h264","send-early/arrive-late ACK snapshot overwrote newer PC codec");
        check(race.m_ownedSettings.at("codec")==json("h264"),"stale ACK snapshot stole PC codec ownership");
        race.AdoptHeadsetOwnedSettings();
        check(SettingsStore::Get().Snapshot().codec=="h264","stale ACK snapshot rolled back SettingsStore");
        const auto fresh=ackReport({{"codec","av1"}},{{"codec",race.m_pcKeyRevisions["codec"]}});
        race.ApplyClientInfo(fresh);
        check(!race.m_ownedSettings.count("codec"),"fresh ACK did not transfer codec ownership");
    }
    {
        ClientSession merge;
        merge.Enqueue(ackReport({{"codec","hevc"}},{{"codec",1}}));
        merge.Enqueue(ackReport({{"codec","av1"},{"adaptiveBitrate",false}},{{"codec",2},{"adaptiveBitrate",1}}));
        merge.Enqueue(ackReport({{"desktopFps",90}},{{"desktopFps",3}}));
        check(merge.m_queue.size()==1,"ACK reports did not coalesce");
        const auto& queued=merge.m_queue.front();
        check(queued["settings"]["codec"]==json("av1") && queued["settings"]["adaptiveBitrate"]==json(false) &&
                  queued["settings"]["desktopFps"]==json(90),"coalesced ACK report lost a per-key value");
        check(queued["ackPcRevisions"]["codec"]==json(2) &&
                  queued["ackPcRevisions"]["adaptiveBitrate"]==json(1) &&
                  queued["ackPcRevisions"]["desktopFps"]==json(3),"coalesced ACK report lost a per-key send revision");
    }
    {
        SettingsStore::Get().Update([](Settings& s) {
            s.codec="h264"; s.foveaSize=0.35f; s.foveaPeriphery=0.45f; s.adaptiveBitrate=true;
            s.syncedSettingOwners.clear();
        });
        Settings disconnected=SettingsStore::Get().Snapshot();
        MarkPcOwnedSyncedSettings(disconnected,json{{"codec","av1"},{"foveaSize",0.40f},{"foveatedEncoding",false}});
        disconnected.codec="av1"; disconnected.foveaSize=0.40f; disconnected.foveatedEncoding=false;
        disconnected.syncedSettingOwners["adaptiveBitrate"]="headset";
        SettingsStore::Get().Update([&](Settings& s){s=disconnected;});
        check(SettingsStore::Get().Snapshot().syncedSettingOwners.at("codec")=="pc" &&
                  SettingsStore::Get().Snapshot().syncedSettingOwners.at("gazeFoveation")=="pc",
              "disconnected PC edit did not persist pc ownership");
        ClientSession reconnect;
        reconnect.LoadPersistedPcOwnership();
        check(reconnect.m_ownedSettings.at("codec")==json("av1") &&
                  reconnect.m_ownedSettings.at("foveaSize")==json(0.40f) &&
                  reconnect.m_ownedSettings.at("gazeFoveation")==json(false),
              "fresh session did not preload persisted PC-owned values");
        check(reconnect.m_pcKeyRevisions["codec"]>0 && reconnect.m_pcKeyRevisions["foveaSize"]>0 &&
                  !reconnect.m_ownedSettings.count("adaptiveBitrate"),
              "fresh session did not initialize PC-only revisions");
        reconnect.ApplyClientInfo(ackReport({{"codec","hevc"},{"foveaSize",0.65f},{"adaptiveBitrate",false}},json::object()));
        check(reconnect.StreamSettings().codec=="av1" && reconnect.StreamSettings().foveaSize==0.40f,
              "old hello snapshot overwrote persisted PC-owned values");
        check(!reconnect.StreamSettings().adaptiveBitrate,"genuine headset-owned key was not adopted");
        reconnect.AdoptHeadsetOwnedSettings();
        const Settings saved=SettingsStore::Get().Snapshot();
        check(saved.codec=="av1" && saved.foveaSize==0.40f && !saved.adaptiveBitrate,
              "reconnect adoption rolled back PC-owned values or dropped headset-owned value");
        check(saved.syncedSettingOwners.at("codec")=="pc" &&
                  saved.syncedSettingOwners.at("adaptiveBitrate")=="headset",
              "reconnect did not preserve per-key persistent owners");
        check(reconnect.OwnedSettingsJson().at("codec")==json("av1"),
              "fresh session did not publish restored PC ownership");
    }
    ClientSession queue;
    for(int i=0;i<200;++i) {
        queue.Enqueue(report(queue,{{"adaptiveBitrate",bool(i%2)}}));
        queue.OnStreamProfileChanged();
        queue.OnSettingsChanged({{"adaptiveBitrate",bool(i%2)}});
    }
    check(queue.m_queue.size()==3,"pending queue did not coalesce");
    check(queue.m_queue.front()["settings"]["adaptiveBitrate"]==true,"latest value lost");
    queue.Enqueue({{"type","lifecycle-barrier"}});
    queue.OnStreamProfileChanged();
    check(queue.m_queue.size()==5,"coalescing crossed lifecycle barrier");
    SettingsStore::Get().Update([](Settings& s){ s.recordLogs=false; });
    queue.OnSettingsChanged({{"recordLogs",false}});
    check(queue.hmdLogsClosed==1,"recordLogs=false did not close open hmd log handles");
    ClientSession partial;
    partial.Enqueue(report(partial,{{"codec","hevc"}}));
    partial.OwnSyncedSettings({{"codec","av1"}},[]{SettingsStore::Get().Update([](Settings& s){s.codec="av1";});});
    partial.Enqueue(report(partial,{{"adaptiveBitrate",false}}));
    check(partial.m_queue.size()==1,"partial merge failed");
    partial.ApplyClientInfo(partial.m_queue.front());
    partial.AdoptHeadsetOwnedSettings();
    check(partial.StreamSettings().codec=="av1","merged report upgraded stale field revision");
    check(!partial.StreamSettings().adaptiveBitrate,"partial merge dropped another key");
    check(partial.m_ownedSettings.contains("codec"),"stale report stole ownership");
    for(int i=0;i<40;++i) {
        auto stale=report(partial,{{"adaptiveBitrate",true},{"streamProfile",2}});
        partial.OwnSyncedSettings({{"adaptiveBitrate",false},{"streamProfile",0}},[]{
            SettingsStore::Get().Update([](Settings& s){s.adaptiveBitrate=false;s.streamProfile=0;});
        });
        partial.ApplyClientInfo(stale);
        partial.AdoptHeadsetOwnedSettings();
        check(!SettingsStore::Get().Snapshot().adaptiveBitrate,"stale headset overwrote PC");
        check(partial.SyncedSettingsForUi()["streamProfile"]==0,"UI differs from latest PC setting");
        auto fresh=report(partial,{{"adaptiveBitrate",true},{"streamProfile",2}});
        partial.ApplyClientInfo(fresh);
        partial.AdoptHeadsetOwnedSettings();
        check(SettingsStore::Get().Snapshot().adaptiveBitrate,"headset true did not persist");
        check(SettingsStore::Get().Snapshot().streamProfile==0,"legacy headset profile regained PC ownership");
        check(partial.SyncedSettingsForUi()["adaptiveBitrate"]==true,"UI differs from latest headset setting");
        check(partial.SyncedSettingsForUi()["streamProfile"]==0,"legacy profile leaked into UI");
        check(partial.StreamSettings().streamProfile==1,"legacy profile changed session state");
        check(!partial.m_ownedSettings.contains("streamProfile"),"legacy profile retained ownership");
        check(partial.m_pcKeyRevisions["streamProfile"]==0,"legacy profile created a PC revision");
        check(!partial.OwnedSettingsJson().contains("streamProfile"),"legacy profile was pushed back");
    }
    {
        ClientSession pc;
        const json changes{{"foveatedEncoding", false}, {"foveaSize", 0.35f},
                           {"foveaPeriphery", 0.45f}, {"streamAudio", false},
                           {"micPassthrough", false}};
        pc.OwnSyncedSettings(changes, [&] {
            SettingsStore::Get().Update([](Settings& s) {
                s.foveatedEncoding = false;
                s.foveaSize = 0.35f;
                s.foveaPeriphery = 0.45f;
                s.streamAudio = false;
                s.micPassthrough = false;
            });
        });
        const auto stream = pc.StreamSettings();
        check(!stream.gazeFoveation && stream.foveaSize == 0.35f && stream.foveaPeriphery == 0.45f &&
                  !stream.streamAudio && !stream.micPassthrough,
              "PC settings did not mirror into StreamSettings");
        check(pc.m_ownedSettings.at("gazeFoveation") == json(false) &&
                  pc.m_ownedSettings.at("foveaSize") == json(0.35f) &&
                  pc.m_ownedSettings.at("foveaPeriphery") == json(0.45f) &&
                  pc.m_ownedSettings.at("streamAudio") == json(false) &&
                  pc.m_ownedSettings.at("micPassthrough") == json(false),
              "PC foveation/audio ownership was not recorded");
        check(pc.m_pcKeyRevisions["gazeFoveation"] == pc.m_pcRevision &&
                  pc.m_pcKeyRevisions["foveaSize"] == pc.m_pcRevision &&
                  pc.m_pcKeyRevisions["foveaPeriphery"] == pc.m_pcRevision &&
                  pc.m_pcKeyRevisions["streamAudio"] == pc.m_pcRevision &&
                  pc.m_pcKeyRevisions["micPassthrough"] == pc.m_pcRevision,
              "PC foveation/audio revisions were not recorded");
        json sentRevisions = json::object();
        const json owned = pc.OwnedSettingsJson(&sentRevisions);
        check(owned.at("gazeFoveation") == json(false) && owned.at("foveaSize") == json(0.35f) &&
                  owned.at("foveaPeriphery") == json(0.45f) && owned.at("streamAudio") == json(false) &&
                  owned.at("micPassthrough") == json(false),
              "PC-owned wire settings did not publish the headset values");
        check(sentRevisions.at("gazeFoveation") == json(pc.m_pcRevision) &&
                  sentRevisions.at("foveaSize") == json(pc.m_pcRevision) &&
                  sentRevisions.at("streamAudio") == json(pc.m_pcRevision),
              "server.info snapshot did not publish per-key send revisions");
        const json status = pc.StatusJson();
        check(status.at("headsetFoveaEffective") == json(true) &&
                  status.at("headsetOwnsFoveaSize") == json(false) &&
                  status.at("headsetOwnsFoveaPeriphery") == json(false),
              "effective foveation incorrectly transferred PC-owned slider control");
        pc.m_ownedSettings.erase("foveaSize");
        check(pc.StatusJson().at("headsetOwnsFoveaSize") == json(true) &&
                  pc.StatusJson().at("headsetOwnsFoveaPeriphery") == json(false),
              "StatusJson did not publish independent per-key fovea ownership");
    }
    for (const char* key : {"foveatedEncoding", "foveaSize", "foveaPeriphery", "streamAudio", "micPassthrough"}) {
        ClientSession pc;
        pc.OnSettingsChanged(json{{key, nullptr}});
        check(!pc.m_queue.empty() && std::any_of(pc.m_queue.begin(), pc.m_queue.end(), [](const json& item) {
                  return item.value("type", std::string()) == "_serverInfo";
              }), "PC foveation/audio change did not queue _serverInfo");
    }
    {
        SettingsStore::Get().Update([](Settings& s) {
            s.foveatedEncoding = true;
            s.foveaSize = 0.20f;
            s.foveaPeriphery = 0.25f;
            s.streamAudio = true;
            s.micPassthrough = true;
        });
        ClientSession headset;
        const int beforePushes = App::Get().pushUiCalls;
        headset.HandleMessage(report(headset, {{"gazeFoveation", false}, {"foveaSize", 0.65f},
                                               {"foveaPeriphery", 0.55f}, {"streamAudio", false},
                                               {"micPassthrough", false}}));
        check(App::Get().pushUiCalls > beforePushes, "headset foveation/audio change did not PushUi");
        const json ui = headset.SyncedSettingsForUi();
        check(ui.at("foveatedEncoding") == json(false) && ui.at("foveaSize") == json(0.65f) &&
                  ui.at("foveaPeriphery") == json(0.55f) && ui.at("streamAudio") == json(false) &&
                  ui.at("micPassthrough") == json(false),
              "SyncedSettingsForUi did not expose headset-effective values");
        const Settings saved = SettingsStore::Get().Snapshot();
        check(!saved.foveatedEncoding && saved.foveaSize == 0.65f && saved.foveaPeriphery == 0.55f &&
                  !saved.streamAudio && !saved.micPassthrough,
              "headset-owned foveation/audio values were not persisted");
    }
    {
        ClientSession pc;
        const auto stale = report(pc, {{"gazeFoveation", true}, {"foveaSize", 0.20f},
                                       {"foveaPeriphery", 0.25f}, {"streamAudio", true},
                                       {"micPassthrough", true}});
        pc.OwnSyncedSettings({{"foveatedEncoding", false}, {"foveaSize", 0.35f},
                              {"foveaPeriphery", 0.45f}, {"streamAudio", false},
                              {"micPassthrough", false}}, [] {
            SettingsStore::Get().Update([](Settings& s) {
                s.foveatedEncoding = false;
                s.foveaSize = 0.35f;
                s.foveaPeriphery = 0.45f;
                s.streamAudio = false;
                s.micPassthrough = false;
            });
        });
        pc.ApplyClientInfo(stale);
        check(pc.m_ownedSettings.count("gazeFoveation") && pc.m_ownedSettings.count("foveaSize") &&
                  pc.m_ownedSettings.count("foveaPeriphery") && pc.m_ownedSettings.count("streamAudio") &&
                  pc.m_ownedSettings.count("micPassthrough"),
              "stale headset report stole PC foveation/audio ownership");
        check(!pc.StreamSettings().gazeFoveation && pc.StreamSettings().foveaSize == 0.35f &&
                  pc.StreamSettings().foveaPeriphery == 0.45f && !pc.StreamSettings().streamAudio &&
                  !pc.StreamSettings().micPassthrough,
              "stale headset report overwrote newer PC foveation/audio values");
    }
    ClientSession legacyOnly;
    legacyOnly.m_desktop[1]=std::make_unique<FakeDesktop>();
    legacyOnly.HandleMessage(report(legacyOnly,{{"streamProfile",2}}));
    check(!legacyOnly.m_restartVr && !legacyOnly.m_restartDesktop,"legacy profile rebuilt video");
    check(legacyOnly.m_queue.empty(),"legacy profile pushed UI");
    ClientSession concurrent;
    auto waitingReport=report(concurrent,{{"adaptiveBitrate",true}});
    std::promise<void> saving, reporting;
    auto savingStarted=saving.get_future();
    auto reportStarted=reporting.get_future();
    auto pc=std::async(std::launch::async,[&]{
        concurrent.OwnSyncedSettings({{"adaptiveBitrate",false}},[&]{
            saving.set_value();
            reportStarted.wait();
            SettingsStore::Get().Update([](Settings& s){s.adaptiveBitrate=false;});
        });
    });
    savingStarted.wait();
    auto headset=std::async(std::launch::async,[&]{
        reporting.set_value();
        concurrent.ApplyClientInfo(waitingReport);
        concurrent.AdoptHeadsetOwnedSettings();
    });
    pc.get(); headset.get();
    check(!SettingsStore::Get().Snapshot().adaptiveBitrate,"concurrent old report overwrote PC save");
    check(concurrent.SyncedSettingsForUi()["adaptiveBitrate"]==false,"concurrent UI snapshot mismatch");
    ClientSession cooldown;
    cooldown.m_lastSettingsRestartNs=rc::NowNs();
    cooldown.ScheduleVideoRestart(true,false);
    check(cooldown.m_restartDueNs>=cooldown.m_lastSettingsRestartNs+3'000'000'000LL,"cooldown was shortened");
    cooldown.ScheduleVideoRestart(false,true);
    check(cooldown.m_restartVr && cooldown.m_restartDesktop,"cooldown dropped a dirty stream");
    ClientSession audio;
    audio.OnSettingsChanged({{"pcName","name"}});
    check(audio.m_queue.size()==1 && audio.m_queue.front()["type"]=="_serverInfo","unrelated edit rebuilt audio");
    ClientSession batch;
    batch.m_desktop[1]=std::make_unique<FakeDesktop>();
    batch.HandleMessage(report(batch,{{"codec","hevc"}}));
    check(batch.m_restartVr && batch.m_restartDesktop,"combined change lost a stream restart");
    check(batch.vrRestarts==0,"headset handler restarted immediately");
    ClientSession burst;
    burst.m_desktop[1]=std::make_unique<FakeDesktop>();
    burst.Start();
    const auto start=std::chrono::steady_clock::now();
    for(int i=0;i<20;++i) {
        burst.Enqueue(report(burst,{{"adaptiveBitrate",bool(i%2)}}));
        burst.OnStreamProfileChanged();
        std::this_thread::sleep_for(100ms);
    }
    const auto last=std::chrono::steady_clock::now();
    std::this_thread::sleep_for(500ms);
    const auto drain=std::chrono::steady_clock::now();
    {
        std::lock_guard lock(burst.m_queueMutex);
        check(burst.m_queue.empty() && burst.m_restartDueNs==0,"burst not drained");
    }
    check(burst.vrRestarts>0 && burst.vrRestarts<=2,"burst exceeds two VR rebuilds");
    check(burst.desktopRestarts==burst.vrRestarts,"batch split VR and desktop rebuilds");
    check(burst.errors==0,"worker exception");
    burst.Close();
    ClientSession idle;
    idle.m_vr.reset();
    idle.RestartVideoForProfile(true,true);
    check(idle.vrRestarts==0 && idle.desktopRestarts==0,"idle edit started streaming");
    ClientSession cancel;
    cancel.ScheduleVideoRestart(true,true);
    const auto closing=std::chrono::steady_clock::now();
    cancel.Start();
    cancel.Close();
    check(std::chrono::steady_clock::now()-closing<100ms,"close waits for debounce");
    json result={{"kind","production-method CPU harness; streams/store stubbed"},{"baselineVrRestarts",baseline.vrRestarts.load()},
        {"burstVrRestarts",burst.vrRestarts.load()},{"burstDesktopRestarts",burst.desktopRestarts.load()},
        {"clicks",20},{"burstMs",std::chrono::duration_cast<std::chrono::milliseconds>(last-start).count()},
        {"drainCheckMs",std::chrono::duration_cast<std::chrono::milliseconds>(drain-last).count()},
        {"alternatingRounds",40},{"concurrentSaveReport","PASS"},{"r4StatusOwnership","PASS"},{"round7StaticGuards","PASS"},{"pendingAfter200Edits",3},{"status","PASS"}};
    std::puts(result.dump(2).c_str());
    return 0;
} catch(const std::exception& e) { std::fprintf(stderr,"FAIL: %s\n",e.what()); return 1; }
}
'''


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.out.mkdir(parents=True, exist_ok=True)
    baseline = subprocess.check_output(["git", "-C", str(REPO), "show", "636f9a4:pc/streamer/src/session/client_session.cpp"], encoding="utf-8")
    assert 'if (type == "_profile") return RestartVideoForProfile();' in baseline
    methods = ["void ClientSession::Enqueue(", "void ClientSession::ScheduleVideoRestart(",
               "void ClientSession::WorkerLoop(", "void ClientSession::ApplyClientInfo(",
               "void ClientSession::LoadPersistedPcOwnership(",
               "bool ClientSession::AdoptHeadsetOwnedSettings(", "void ClientSession::OwnSyncedSettings(",
               "json ClientSession::SyncedSettingsForUi(", "json ClientSession::OwnedSettingsJson(",
               "json ClientSession::StatusJson(",
               "void ClientSession::OnSettingsChanged(",
               "void ClientSession::OnStreamProfileChanged(", "void ClientSession::RestartVideoForProfile("]
    app = (REPO / "pc/streamer/src/app.cpp").read_text(encoding="utf-8")
    settings = (REPO / "pc/streamer/src/settings.h").read_text(encoding="utf-8")
    effects = block(app, "std::string App::ApplySettingSideEffects(")
    expression = re.search(r'if \((changed\.contains\("streamProfile"\).*?)\)\s*session->OnStreamProfileChanged\(\);', effects, re.S)[1]
    declared = settings.split("// Video", 1)[1].split("// Audio", 1)[0]
    keys = set(re.findall(r'^\s*(?:bool|int|float|std::string)\s+(\w+)\s*=', declared, re.M))
    assert set(re.findall(r'changed\.contains\("(\w+)"\)', expression)) == keys
    assert effects.count("session->OnStreamProfileChanged();") == 1
    assert not re.search(r'\b(?:StartVr|StartDesktop|RestartVr|RunAsync)\s*\(', effects)
    assert '"settings", SettingsForUi()' in block(app, "json App::StateJson()")
    set_settings = block(app, 'if (type == "setSettings")')
    assert '"settings", SettingsForUi()' in set_settings
    assert "MarkPcOwnedSyncedSettings(s, changes);" in set_settings
    constructor = block(CPP, "ClientSession::ClientSession(")
    assert constructor.index("LoadPersistedPcOwnership();") < constructor.index("ApplyClientInfo(initialInfo);")
    assert '{"syncedSettingOwners", syncedSettingOwners}' in block(SETTINGS_CPP, "json Settings::ToJson(")
    connect = block(block(CPP, "void ClientSession::HandleMessage("), "if (type == rc::msg::kClientInfo)")
    assert connect.index("AdoptHeadsetOwnedSettings();") < connect.index("StartVr();")
    # Privacy contract: the headset's log view must omit secrets/personal fields, and
    # every omitted key must really exist in its ToJson (a typo would silently leak).
    hmd_settings = (REPO / "headset/app/src/main/cpp/app/settings.cpp").read_text(encoding="utf-8")
    hmd_app = HEADSET_CPP
    audio_header = (REPO / "headset/app/src/main/cpp/media/audio.h").read_text(encoding="utf-8")
    audio_cpp = (REPO / "headset/app/src/main/cpp/media/audio.cpp").read_text(encoding="utf-8")
    assert "bool Running() const;" in audio_header
    assert audio_cpp.count("bool AudioPlayer::Running() const {") == 2
    apply_pc = block(hmd_app, "void App::ApplyPcSettings(")
    audio_runtime = block(hmd_app, "void App::ApplyAudioRuntimeFromSettings(")
    local_stream = block(hmd_app, "void App::ApplyStreamSettings(")
    assert apply_pc.index("SaveSettings();") < apply_pc.index("ApplyAudioRuntimeFromSettings();")
    assert "ApplyAudioRuntimeFromSettings();" in local_stream
    assert "SendControl" not in audio_runtime and "kUpdateSettings" not in audio_runtime
    assert "m_audio.Running()" in audio_runtime and "m_mic.Running()" in audio_runtime
    assert hmd_app.count("ApplyAudioRuntimeFromSettings();") == 3
    omit_match = re.search(r"for \(const char\* omit : \{([^}]*)\}\)", hmd_app)
    assert omit_match, "HeadsetSettingsForLog omit list not found in app.cpp"
    omitted = set(re.findall(r'"(\w+)"', omit_match[1]))
    assert 's["ackPcRevisions"] = m_appliedPcRevisions;' in block(hmd_app, "json App::StreamSettingsForPc()")
    assert 'm_appliedPcRevisions[it.key()] = uint64_t(revision);' in block(hmd_app, "void App::ApplyPcSettings(")
    assert hmd_app.count("m_appliedPcRevisions.clear();") == 2
    assert {"deviceSecret", "cloudRefreshToken", "cloudUserName", "lastPc", "lastPcAddress",
            "manualPc", "cloudServer", "vrMenuHints", "keyboard"} <= omitted
    for key in omitted:
        assert '{"%s"' % key in hmd_settings, f"omitted key {key} missing from HeadsetSettings::ToJson"
    config_header = (REPO / "pc/streamer/src/stream/stream_config.h").read_text(encoding="utf-8")
    assert config_header.count("cfg.profile = rc::ProfileFromId(pc.streamProfile);") == 2
    for method, builder in (("void ClientSession::StartVr()", "BuildVrStreamConfigGuarded(eff,"),
                            ("void ClientSession::StartDesktop(", "BuildDesktopStreamConfig(eff,")):
        body = block(CPP, method)
        assert "const Settings eff = EffectiveSettings(pc);" in body
        assert builder in body
        assert "cfg.adaptive = slowPath || (st.adaptiveBitrate && pc.adaptiveBitrate)" in config_header
        assert f"m_restart{'Vr' if 'StartVr' in method else 'Desktop'} = false;" in body
    auto_tune = block(CPP, "void ClientSession::RunAutoTune()")
    assert "sig.decodeMs = vs.clientDecodeMs;" in auto_tune
    assert "sig.lastFrameNs = vs.lastFrameNs;" in auto_tune
    assert "sig.lastFeedbackNs = vs.lastFeedbackNs;" in auto_tune
    assert "sig.streamActive = m_vr && m_vr->Running() && !m_vr->Paused();" in auto_tune
    assert "m_autoTune.UpdateWithEvidence(sig, in, now)" in auto_tune
    assert "if (!sig.streamActive || !rc::HasFreshSignals(sig, now)) return;" in auto_tune
    apply_info = block(CPP, "void ClientSession::ApplyClientInfo(")
    assert 'IntField(s, "streamProfile"' not in apply_info
    assert 'std::string(key) == rc::synced::kStreamProfile || !s.contains(key)' in apply_info
    assert 'for (const char* key : kSessionSyncedKeys)' in apply_info
    assert 'hasAck ? "ackPcRevisions" : "_pcRevisions"' in apply_info
    send_server = block(CPP, "void ClientSession::SendServerInfo(")
    assert "OwnedSettingsJson(&pcRevisions)" in send_server
    assert '{"pcRevisions", std::move(pcRevisions)}' in send_server
    status = block(CPP, "json ClientSession::StatusJson(")
    assert 'j["headsetOwnsFoveaSize"] = !m_ownedSettings.count("foveaSize");' in status
    assert 'j["headsetOwnsFoveaPeriphery"] = !m_ownedSettings.count("foveaPeriphery");' in status
    assert 'j["headsetFoveaEffective"] = m_vr &&' in status
    on_control = block(CPP, "void ClientSession::OnControl(")
    assert "m_pcKeyRevisions" not in on_control
    assert "Enqueue(std::move(m));" in on_control
    own = block(CPP, "void ClientSession::OwnSyncedSettings(")
    # Task 4.2c: the session synced set (kSessionSyncedKeys) dropped kStreamProfile
    # entirely, so the per-key skip shrank to the plain contains guard.
    assert 'for (const char* key : kSessionSyncedKeys)' in own
    assert 'if (!changed.contains(key)) continue;' in own
    assert 'm_pcKeyRevisions.erase(rc::synced::kStreamProfile);' not in own
    update = block(CPP, "void ClientSession::HandleMessage(")
    assert "profileChanged" not in update
    sender = (REPO / "pc/streamer/src/stream/video_sender.cpp").read_text(encoding="utf-8")
    send = block(sender, "void VideoSender::Send(")
    assert send.index("m_packetizer.SendFrame(") < send.index("m_lastFrameNs.store(")
    assert "m_lastFrameNs.store(now, std::memory_order_release)" in send
    feedback = block(sender, "void VideoSender::OnFeedback(")
    assert feedback.index("const bool measured = fb.queueDelayMs >= 0;") < feedback.index("m_lastFeedbackNs.store(")
    assert feedback.index("m_lossAvg.store(") < feedback.index("m_lastFeedbackNs.store(")
    assert "m_lastFeedbackNs.store(now, std::memory_order_release)" in feedback
    stats = block(sender, "VideoSenderStats VideoSender::Stats(")
    assert "m_lastFrameNs.load(std::memory_order_acquire)" in stats
    assert "m_lastFeedbackNs.load(std::memory_order_acquire)" in stats
    vr_header = (REPO / "pc/streamer/src/stream/vr_stream.h").read_text(encoding="utf-8")
    apply_rung = block(vr_header, "void ApplyProfileRung(")
    assert apply_rung.index("m_liveProfile.store(") < apply_rung.index("m_pendingProfile.store(")
    assert "m_pendingMinQp" not in vr_header
    vr = (REPO / "pc/streamer/src/stream/vr_stream.cpp").read_text(encoding="utf-8")
    encoder_loop = block(vr, "void VrStream::RunEncoder(")
    assert "m_liveProfile(int(config.profile))" in vr
    assert "rc::ProfileFromId(m_liveProfile.load(std::memory_order_relaxed))" in encoder_loop
    assert "ec.profile = liveProfile;" in encoder_loop
    assert "ec.profile = m_config.profile" not in encoder_loop
    assert "encoder->SetProfile(liveProfile)" in encoder_loop
    sender_loop = block(vr, "void VrStream::RunSender(")
    assert "m_pendingProfile.exchange(-1" in sender_loop
    assert "m_sender.SetProfile(rc::ProfileFromId(pendingProfile))" in sender_loop
    encoder_header = (REPO / "pc/streamer/src/encode/encoder.h").read_text(encoding="utf-8")
    assert "virtual bool SetProfile(rc::StreamProfile /*profile*/) { return false; }" in encoder_header
    nvenc = (REPO / "pc/streamer/src/encode/nvenc_encoder.cpp").read_text(encoding="utf-8")
    set_profile = block(nvenc, "bool SetProfile(rc::StreamProfile profile) override")
    assert "const auto q = rc::ProfileParams(profile);" in set_profile
    assert "const auto plan = RatePlan(profile, now);" in set_profile
    assert "ApplyBudget(candidateConfig, plan);" in set_profile
    assert "candidateConfig.rcParams.minQP.qpInterP = qp;" in set_profile
    assert "nvEncReconfigureEncoder" in set_profile
    assert set_profile.index("if (!ok)") < set_profile.index("m_config.profile = profile;")
    assert set_profile.index("m_config.profile = profile;") < set_profile.index("m_encodeConfig = candidateConfig;")
    assert 'GetEnvironmentVariableA("RINCAST_CADENCE_FILL", text, sizeof(text)) == 1' in nvenc
    assert "text[0] == '1'" in nvenc
    rate_plan = block(nvenc, "rc::EncoderRatePlan RatePlan(rc::StreamProfile profile, int64_t now) const")
    assert "CadenceFillExperiment() && m_cappedVbr" in rate_plan
    assert "profile == rc::StreamProfile::Quality" in rate_plan
    assert "!m_config.desktop &&\n                                 !startup && m_config.fps > 0" in rate_plan
    assert "const bool pressure = !cadenceFill &&" in rate_plan
    assert "fillOn && !cadenceFill, cadenceFill);" in rate_plan
    reconfigure = block(nvenc, "void ReconfigureRate(int64_t now)")
    assert "ApplyBudget(candidateConfig, plan);" in reconfigure
    assert "rc::ClampVbvInitialDelay(candidateConfig.rcParams.vbvInitialDelay, plan.budget.vbvBufferSize)" in reconfigure
    assert "candidateInit.frameRateNum = plan.rateNum;" in reconfigure
    assert "const bool ok = rc::ApplyEncoderRateTransaction(" in reconfigure
    assert reconfigure.index("const bool ok = rc::ApplyEncoderRateTransaction(") < reconfigure.index("m_encodeConfig = candidateConfig;")
    assert "// resetEncoder/forceIDR 为零" in reconfigure
    assert "RINCAST_CADENCE_FILL" not in settings
    assert "RINCAST_CADENCE_FILL" not in config_header
    motion_header = (REPO / "pc/streamer/src/stream/motion_estimator.h").read_text(encoding="utf-8")
    motion_cpp = (REPO / "pc/streamer/src/stream/motion_estimator.cpp").read_text(encoding="utf-8")
    assert "static constexpr int kReadbackSlots = 4;" in motion_header
    assert "Microsoft::WRL::ComPtr<ID3D11Texture2D> m_staging[kReadbackSlots];" in motion_header
    assert "Microsoft::WRL::ComPtr<ID3D11Query> m_readQuery[kReadbackSlots];" in motion_header
    assert "bool m_readPending[kReadbackSlots]{};" in motion_header
    assert "bool HasPendingRead() const" in motion_header
    assert "void ResetPrevious()" in motion_header
    assert "bool QueueRead(ID3D11DeviceContext* ctx, const rc::MotionReadbackTiming& timing);" in motion_header
    assert "bool TryRead(ID3D11DeviceContext* ctx, std::vector<float>& out, rc::MotionReadbackTiming& timing, bool& slotConsumed);" in motion_header
    queue_read = block(motion_cpp, "bool MotionEstimator::QueueRead(")
    assert "ctx->CopyResource(m_staging[slot].Get(), m_field.tex.Get());" in queue_read
    assert "ctx->End(m_readQuery[slot].Get());" in queue_read
    assert "m_readPending[slot] = true;" in queue_read
    try_read = block(motion_cpp, "bool MotionEstimator::TryRead(")
    assert "D3D11_ASYNC_GETDATA_DONOTFLUSH" in try_read
    assert "if (!done) return false;" in try_read
    assert try_read.index("if (!done) return false;") < try_read.index("D3D11_MAP_READ, 0, &map")
    assert try_read.index("D3D11_MAP_READ, 0, &map") < try_read.rindex("m_readPending[slot] = false;")
    sync_read = block(motion_cpp, "bool MotionEstimator::Read(")
    assert "D3D11_MAP_READ, 0, &map" in sync_read
    assert "D3D11_MAP_FLAG_DO_NOT_WAIT" not in sync_read
    assert 'GetEnvironmentVariableA("RINCAST_ASYNC_MOTION", text, sizeof(text)) == 1' in vr
    assert "text[0] == '0'" in vr
    run = block(vr, "void VrStream::Run(")
    motion_policy = (REPO / "shared/include/rc/motion_field.h").read_text(encoding="utf-8")
    assert "const bool asyncMotion = AsyncMotionReadback();" in run
    assert "rc::ShouldResetMotionPrevious(fs.frameIndex, lastMotionFrameIndex, motionSkipPending)" in run
    assert "if (!previousFrameIndex) return false;" in motion_policy
    assert "currentFrameIndex - previousFrameIndex != 1 &&" in motion_policy
    assert "!(deliberateSkipPending && currentFrameIndex - previousFrameIndex == 2)" in motion_policy
    assert "motion.ResetPrevious();" in run
    assert "if (motionValid && asyncMotion)" in run
    assert "motion.QueueRead(ctx.Get(), timing)" in run
    assert "WaitForMotionField(" in vr
    flow = block(vr, "void VrStream::LogFrameFlow(")
    assert flow.index("overruns1s %u") < flow.index("motionPending %u")
    assert "m_diagMotionPending = 0;" in flow
    assert "RINCAST_ASYNC_MOTION" not in settings
    assert "RINCAST_ASYNC_MOTION" not in config_header
    assert 'Enqueue(json{{"type", "_profile"}});' in block(CPP, "void ClientSession::OnStreamProfileChanged()")
    handler = block(block(CPP, "void ClientSession::HandleMessage("), "if (type == rc::msg::kUpdateSettings)")
    dispatch = '''void ClientSession::HandleMessage(const json& m) {
        ++handled;
        const std::string type=m.value("type","");
        if(type=="_profile") return ScheduleVideoRestart(true,true);
        if(type=="_rebuild") return RestartVideoForProfile(m.value("vr",false),m.value("desktop",false));
    ''' + handler + "\n}\n"
    session_keys = block(SETTINGS_HEADER, "inline constexpr const char* kSessionSyncedKeys[] =") + ";"
    source = PRELUDE.replace("// __SESSION_SYNCED_KEYS__", session_keys)
    source += block(HEADER, "struct ClientCaps") + ";\n" + block(HEADER, "struct ClientStreamSettings") + ";\n" + CLASS
    source += block(SETTINGS_CPP, "void MarkPcOwnedSyncedSettings(") + "\n"
    source += "\n".join(block(CPP, name) for name in methods) + "\n" + dispatch
    source += block(baseline, "void ClientSession::RestartVideoForProfile()").replace("ClientSession::RestartVideoForProfile()", "ClientSession::BaselineRestartVideoForProfile()")
    source += TESTS
    cpp = args.out / "settings-harness.cpp"
    cpp.write_text(source, encoding="utf-8")
    cache_candidates = [REPO / "build/pc/CMakeCache.txt", REPO / "build/CMakeCache.txt"]
    cache_path = next((p for p in cache_candidates if p.exists()), None)
    assert cache_path is not None, "CMakeCache.txt not found under build/pc or build"
    cache = cache_path.read_text(encoding="utf-8")
    compiler_bin = Path(re.search(r"^CMAKE_AR:FILEPATH=(.*)$", cache, re.M)[1]).parent
    msvc = compiler_bin.parents[2]
    sdk = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / "Windows Kits/10"
    version = sorted(p.name for p in (sdk / "Include").iterdir() if (p / "um/Windows.h").exists())[-1]
    env = {k: os.environ[k] for k in ("SYSTEMROOT", "WINDIR", "TEMP", "TMP") if k in os.environ}
    env["PATH"] = str(compiler_bin) + r";C:\Windows\System32"
    env["INCLUDE"] = ";".join(map(str, [msvc / "include", sdk / "Include" / version / "ucrt", sdk / "Include" / version / "shared", sdk / "Include" / version / "um", REPO / "third_party", REPO / "shared/include", REPO / "pc/streamer/src"]))
    env["LIB"] = ";".join(map(str, [msvc / "lib/x64", sdk / "Lib" / version / "ucrt/x64", sdk / "Lib" / version / "um/x64"]))
    exe = args.out / "settings-harness.exe"
    built = subprocess.run([str(compiler_bin / "cl.exe"), "/nologo", "/utf-8", "/std:c++20", "/EHsc", "/O2", "/DNDEBUG", str(cpp), "/Fe:" + str(exe)], cwd=args.out, env=env, capture_output=True)
    (args.out / "settings-harness-build.log").write_bytes(built.stdout + built.stderr)
    if built.returncode:
        print((built.stdout + built.stderr).decode("utf-8", errors="replace"))
        return built.returncode
    result = subprocess.run([str(exe)], capture_output=True, timeout=20)
    (args.out / "settings-harness-result.json").write_bytes(result.stdout)
    print((result.stdout + result.stderr).decode("utf-8", errors="replace"))
    if result.returncode:
        return result.returncode
    r3_source = R3_PRELUDE + block(HEADSET_CPP, "void App::ApplyPcSettings(") + "\n"
    r3_source += block(HEADSET_CPP, "void App::ApplyAudioRuntimeFromSettings(") + "\n" + R3_TESTS
    r3_cpp = args.out / "headset-audio-harness.cpp"
    r3_cpp.write_text(r3_source, encoding="utf-8")
    r3_exe = args.out / "headset-audio-harness.exe"
    r3_built = subprocess.run([str(compiler_bin / "cl.exe"), "/nologo", "/utf-8", "/std:c++20", "/EHsc", "/O2", "/DNDEBUG", str(r3_cpp), "/Fe:" + str(r3_exe)], cwd=args.out, env=env, capture_output=True)
    (args.out / "headset-audio-harness-build.log").write_bytes(r3_built.stdout + r3_built.stderr)
    if r3_built.returncode:
        print((r3_built.stdout + r3_built.stderr).decode("utf-8", errors="replace"))
        return r3_built.returncode
    r3_result = subprocess.run([str(r3_exe)], capture_output=True, timeout=20)
    (args.out / "headset-audio-harness-result.json").write_bytes(r3_result.stdout)
    print((r3_result.stdout + r3_result.stderr).decode("utf-8", errors="replace"))
    return r3_result.returncode


if __name__ == "__main__":
    raise SystemExit(main())
