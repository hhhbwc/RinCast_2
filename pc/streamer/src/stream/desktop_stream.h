// Streams one monitor: capture -> colour convert -> encode -> send.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <thread>

#ifdef _WIN32
#include "../capture/desktop_capture.h"
#include "../capture/remote_desktop_capture.h"
#include "../encode/color_convert.h"
#endif
#include "../capture/monitors.h"
#include "../encode/encoder.h"
#include "video_sender.h"

namespace rcs {

struct DesktopStreamConfig {
    // VR is streaming: the desktop drops its two-pass (sharp text is worthless next
    // to a VR startup that dipped 47 -> 20 -> 5 fps while both encoders ran).
    rc::VideoCodec codec = rc::VideoCodec::HEVC;
    bool tenBit = false;
    uint32_t width = 0;
    uint32_t height = 0;
    float fps = 60;
    uint32_t bitrateKbps = 20000;
    int fecPercent = 5;
    bool adaptive = true;
    rc::StreamProfile profile = rc::StreamProfile::Balanced;  // what to favour (latency / balanced / quality)
    uint32_t startBitrateKbps = 0;  // adaptive: where to start (0 = at bitrateKbps)
    bool pace = false;              // internet paths: no bursts
    bool cheapEncode = false;       // VR in flight: the desktop gives up two-pass
    bool adaptiveQuant = true;
};

// Progressive backoff for DesktopStream (re)init attempts after device loss or transient capture
// failures: 200, 400, 800, 1600, then 2000 ms capped. Kept pure so the schedule is unit-tested
// offline (the retry loop itself is hardware-bound).
inline int64_t ComputeDesktopInitRetryDelayMs(uint32_t consecutiveFailures) {
    const uint32_t shift = std::min<uint32_t>(consecutiveFailures, 4u);
    return std::min<int64_t>(2000, int64_t(200) << shift);
}

class DesktopStream {
   public:
    DesktopStream(rc::Connection* connection, uint8_t streamId, const MonitorInfo& monitor,
                  const DesktopStreamConfig& config);
    ~DesktopStream();

    bool Start();
    // Stops production without joining the capture thread (R32 P0-3): flags + wake-ups only, so a
    // teardown task never sits on a seconds-long join in the session FIFO. Stop() = Quiet() + join.
    // A stream is one-shot either way: VideoSender latches its stop, so Quiet() is never undone.
    void Quiet();
    void Stop();
    void RequestKeyframe() { m_sender.RequestKeyframe(); }
    void OnFeedback(const rc::VideoFeedbackPayload& fb) { m_sender.OnFeedback(fb); }
    // Inactive monitors (not looked at) drop to a low frame rate.
    void SetActive(bool active) { m_active = active; }

    json Describe() const;
    // What the encoder is asked for: the same on every OS (desktop_stream_common.cpp).
    EncoderConfig EncoderSettings() const;
    VideoSenderStats Stats() { return m_sender.Stats(); }
    const MonitorInfo& Monitor() const { return m_monitor; }
    bool Failed() const { return m_failed; }

   private:
    // Captures, encodes and sends until Stop: the platform's part (see desktop_stream_common.cpp).
    void Run();

    rc::Connection* m_connection;
    uint8_t m_streamId;
    MonitorInfo m_monitor;
    DesktopStreamConfig m_config;
    VideoSender m_sender;
    std::mutex m_captureMutex;
    DesktopCaptureSource* m_activeCapture = nullptr;
    std::thread m_thread;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_active{true};
    std::atomic<bool> m_failed{false};
};

}  // namespace rcs
