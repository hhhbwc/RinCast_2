// Audio: PC audio -> headset (WASAPI loopback + Opus) and headset mic -> PC
// (Opus -> a virtual microphone's render side, which its driver loops back
// into the matching capture endpoint).
//
// Two virtual device sets are supported:
//   RinCast: "RinCast Speaker", "RinCast Microphone" (+ internal "RinCast Microphone Feed")
//   Steam:   "Steam Streaming Speakers", "Steam Streaming Microphone" (render and capture
//            endpoints share the device name; apps record from the capture side)
#pragma once

#include <atomic>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "rc/audio_codec.h"
#include "rc/connection.h"
#include "rc/mic_redundancy.h"

#include "level_meter.h"

namespace rcs {

namespace audio {

enum class DeviceSet { RinCast, Steam };

struct DeviceNames {
    const wchar_t* speaker;   // render endpoint captured with loopback
    const wchar_t* mic;       // capture endpoint apps record from
    const wchar_t* micFeed;   // render endpoint we write the headset mic into
};
const DeviceNames& Names(DeviceSet set);

struct DriverStatus {
    bool speaker = false;
    bool microphone = false;
    bool microphoneFeed = false;
};
DriverStatus QueryDriver(DeviceSet set = DeviceSet::RinCast);

// Endpoints chosen for a session. Null members fall back to the Windows
// default speaker / no microphone.
struct Route {
    const wchar_t* speaker = nullptr;
    const wchar_t* mic = nullptr;
    const wchar_t* micFeed = nullptr;
    std::string speakerSet, micSet;  // "rincast" | "steam" | "" (for the UI)
};
// preference: "auto" (RinCast, then Steam), "rincast", "steam" or "system".
Route ResolveRoute(const std::string& preference);

// Makes the route's endpoints the Windows defaults (remembering the previous
// ones, also on disk) and restores them later. RestoreDefaults at start-up puts
// back what a killed streamer couldn't.
void SwitchDefaults(const Route& route, bool speaker, bool microphone,
                    const std::atomic<bool>* abortFlag = nullptr);
void RestoreDefaults();

// Level meters for the UI's Audio page. The audio threads measure nothing until the meters
// are switched on; while they are on, they raise a peak and the reader takes it.
void SetLevelMetersEnabled(bool enabled);
void ResetLevelMeters();
float TakeSpeakerPeak();  // 0..1 since the last take, then starts over
float TakeMicPeak();

}  // namespace audio

class AudioStreamer {
   public:
    ~AudioStreamer() { Stop(); }
    // speakerName: render endpoint to capture; null follows the Windows default.
    bool Start(rc::Connection* connection, const wchar_t* speakerName, int bitrate);
    void Stop();

   private:
    void Run();
    rc::Connection* m_connection = nullptr;
    std::wstring m_speakerName;
    int m_bitrate = 128000;
    std::thread m_thread;
    std::atomic<bool> m_running{false};
    std::shared_ptr<void> m_platform;  // what a platform keeps besides the thread (macOS: its capture)
};

class MicPlayer {
   public:
    ~MicPlayer() { Stop(); }
    // feedName: render endpoint of the virtual microphone to write into; micName: its
    // capture endpoint (apps record from it), whose sample rate the feed must match.
    bool Start(const wchar_t* feedName, const wchar_t* micName, const std::string& micSet = std::string("rincast"));
    void Stop();
    void PushPacket(const uint8_t* payload, size_t size);  // AudioPacketHeader + opus
    // Caches a MicToPcRedundancy copy so a lost original can be decoded, not concealed.
    void PushRedundancy(const uint8_t* payload, size_t size);
    bool Available() const { return m_available; }

   private:
    void Run();
    std::wstring m_feedName, m_micName;
    std::string m_micSet = "rincast";  // "rincast" | "steam": decides Windows endpoint volume handling
    std::mutex m_pushMutex;  // serializes PushPacket/PushRedundancy against Start/Stop
    rc::AudioDecoder m_decoder;
    rc::JitterBuffer m_jitter;
    std::thread m_thread;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_available{false};
    bool m_driftSmoothEnabled = false;  // smooth jitter drift correction, default off
    uint32_t m_lastSeq = 0;
    int64_t m_lastPacketNs = 0;
    // Application-layer mic redundancy: off unless RINCAST_MIC_REDUNDANCY is set.
    bool m_redundancyEnabled = false;
    rc::MicRedundancyCache m_redundancy;
    std::atomic<uint64_t> m_redundancyRecovered{0};
    std::atomic<uint64_t> m_redundancyPkts{0};
    uint64_t m_lastUnderrunPrint = 0;  // JitterBuffer::UnderrunCount() at the last 10 s line
};

}  // namespace rcs
