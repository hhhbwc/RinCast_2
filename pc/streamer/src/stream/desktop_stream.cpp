#include "desktop_stream.h"

#include <avrt.h>

#include <algorithm>
#include <cmath>
#include <utility>

#include "../gpu.h"
#include "../input/input_injector.h"
#include "rc/platform.h"
#include "rc/stale_flush.h"

#pragma comment(lib, "avrt.lib")

namespace rcs {

DesktopStream::DesktopStream(rc::Connection* connection, uint8_t streamId, const MonitorInfo& monitor,
                             const DesktopStreamConfig& config)
    : m_connection(connection),
      m_streamId(streamId),
      m_monitor(monitor),
      m_config(config),
      m_sender(connection, streamId, config.codec, config.bitrateKbps, config.fecPercent, config.adaptive,
               config.profile) {
    m_config.width = AlignEvenDimension(m_config.width);
    m_config.height = AlignEvenDimension(m_config.height);
    if (config.startBitrateKbps) m_sender.StartAt(config.startBitrateKbps);
}

DesktopStream::~DesktopStream() { Stop(); }

json DesktopStream::Describe() const {
    return {{"streamId", m_streamId},
            {"monitorId", m_monitor.id},
            {"name", m_monitor.name},
            {"index", m_monitor.index},
            {"width", m_config.width},
            {"height", m_config.height},
            {"fps", m_config.fps},
            {"codec", int(m_config.codec)},
            {"primary", m_monitor.primary}};
}

bool DesktopStream::Start() {
    if (m_thread.joinable()) return false;
    m_failed = false;
    m_running = true;
    m_thread = std::thread([this] { Run(); });
    return true;
}

void DesktopStream::Quiet() {
    m_running = false;
    m_sender.RequestStop();
    {
        std::lock_guard lock(m_captureMutex);
        // R32 P1-8: the worker may be rebuilding the pipeline right now; DesktopCaptureSource
        // keeps its own lock around the objects a foreign thread is allowed to touch here.
        if (m_activeCapture) m_activeCapture->CancelIo();
    }
    if (m_thread.joinable()) {
        // Wake any blocking synchronous pipe ReadFile/WriteFile in RemoteDesktopCapture immediately.
        CancelSynchronousIo(reinterpret_cast<HANDLE>(m_thread.native_handle()));
    }
}

void DesktopStream::Stop() {
    Quiet();
    if (m_thread.joinable()) m_thread.join();
}

void DesktopStream::Run() {
    ScopedCoInit com;
    m_sender.SetPacing(m_config.pace);
    struct MmcssGuard {
        HANDLE handle = nullptr;
        ~MmcssGuard() {
            if (handle) AvRevertMmThreadCharacteristics(handle);
        }
    };
    DWORD taskIndex = 0;
    MmcssGuard mmcss{AvSetMmThreadCharacteristicsW(L"Capture", &taskIndex)};

    if (m_config.width < 2 || m_config.height < 2) {
        m_failed = true;
        return;
    }
    const double safeFps =
        (std::isfinite(m_config.fps) && m_config.fps >= 1.0f && m_config.fps <= 1000.0f) ? double(m_config.fps) : 60.0;

    auto adapter = AdapterByLuid(m_monitor.adapterLuid);
    GpuInfo gpu = DescribeAdapter(adapter.Get());
    auto device = CreateDevice(adapter.Get());
    if (!device) {
        m_failed = true;
        return;
    }
    ComPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(&ctx);
    if (!ctx) {
        m_failed = true;
        return;
    }

    DesktopCaptureSource capture;
    struct ActiveCaptureGuard {
        std::mutex& mu;
        DesktopCaptureSource*& slot;
        ActiveCaptureGuard(std::mutex& m, DesktopCaptureSource*& s, DesktopCaptureSource* c) : mu(m), slot(s) {
            std::lock_guard lock(mu);
            slot = c;
        }
        ~ActiveCaptureGuard() {
            std::lock_guard lock(mu);
            slot = nullptr;
        }
    } activeGuard{m_captureMutex, m_activeCapture, &capture};
    ColorConverter converter;
    std::unique_ptr<VideoEncoder> encoder;
    // Progressive backoff for rebuild attempts (device lost / secure desktop): avoids a tight
    // 500 ms retry storm, and sleeps in short slices so Stop() returns promptly.
    auto sleepRetry = [&](int failures) {
        const int64_t delayMs = ComputeDesktopInitRetryDelayMs(uint32_t(failures < 0 ? 0 : failures));
        for (int64_t slept = 0; slept < delayMs && m_running; slept += 25) rc::SleepMs(25);
    };
    int initFailures = 0;
    int64_t lastInitFailLogNs = 0;
    auto initAll = [&]() -> bool {
        if (!m_running) return false;
        if (!device || FAILED(device->GetDeviceRemovedReason())) {
            RC_LOGW("DesktopStream: D3D11 device lost (0x%08lX); recreating device",
                    device ? static_cast<unsigned long>(device->GetDeviceRemovedReason()) : 0ul);
            capture.Shutdown();
            converter = ColorConverter{};
            encoder.reset();
            ctx.Reset();
            device.Reset();
            adapter = AdapterByLuid(m_monitor.adapterLuid);
            gpu = DescribeAdapter(adapter.Get());
            device = CreateDevice(adapter.Get());
            if (!device) return false;
            device->GetImmediateContext(&ctx);
            if (!ctx) {
                device.Reset();
                return false;
            }
            if (!m_running) return false;
        }
        if (!capture.Init(device.Get(), m_monitor, m_config.width, m_config.height)) return false;
        if (!m_running) return false;
        auto tryBuildPipeline = [&](bool tenBit) -> bool {
            if (!converter.Init(device.Get(), m_config.width, m_config.height, tenBit)) return false;
            EncoderConfig ec;
            ec.codec = m_config.codec;
            ec.width = m_config.width;
            ec.height = m_config.height;
            ec.fps = float(safeFps);
            ec.bitrateKbps = m_sender.TargetBitrateKbps();
            ec.profile = m_config.profile;
            ec.tenBit = tenBit;
            ec.desktop = true;
            ec.adaptiveQuant = m_config.adaptiveQuant;
            // Two passes by default; while VR streams the desktop gives them up (T8).
            ec.twoPass = !m_config.cheapEncode;
            ec.inputFormat = converter.Format();
            encoder.reset();
            encoder = CreateEncoder(device.Get(), gpu.vendorId, ec);
            if (encoder) {
                RC_LOGI("DesktopStream %s: encoder=%s codec=%s%s %ux%u @%.0f fps (adapter='%s' luid=%08lx:%08lx rot=%d)",
                        m_monitor.id.c_str(), encoder->Name(), CodecName(ec.codec), ec.tenBit ? " 10-bit" : "",
                        ec.width, ec.height, ec.fps, gpu.name.c_str(),
                        static_cast<unsigned long>(gpu.luid.HighPart), static_cast<unsigned long>(gpu.luid.LowPart),
                        m_monitor.rotation);
            }
            return encoder != nullptr;
        };
        if (tryBuildPipeline(m_config.tenBit)) return true;
        if (m_config.tenBit) {
            RC_LOGW("DesktopStream: 10-bit pipeline unavailable on %s; falling back to 8-bit NV12", gpu.name.c_str());
            if (tryBuildPipeline(false)) {
                m_config.tenBit = false;
                return true;
            }
        }
        return false;
    };
    // Capture can fail transiently (secure desktop); keep retrying with bounded backoff.
    while (m_running && !initAll()) {
        if (rc::NowNs() - lastInitFailLogNs > 10'000'000'000LL) {
            lastInitFailLogNs = rc::NowNs();
            RC_LOGW("DesktopStream %s: pipeline not ready; retrying (failures %d)", m_monitor.id.c_str(),
                    initFailures + 1);
        }
        sleepRetry(initFailures++);
    }
    if (!m_running) return;
    // R32 P2-10: the same reset the rebuild branch does on success. Without it a stream that needed
    // a few tries to come up at all started every later rebuild at that old backoff (5 failures
    // means 2 s before the first retry, not 200 ms).
    initFailures = 0;
    input::WakeDisplays();
    int64_t lastWake = rc::NowNs();

    const int64_t frameInterval = int64_t(1e9 / safeFps);
    const int64_t idleInterval = 1'000'000'000LL;  // heartbeat frame when nothing changes
    // After a change, a few more frames of the same picture spend the bitrate on sharpening
    // it: at low bitrates text would otherwise stay blurry after scrolling.
    const int64_t refineNs = 2'000'000'000LL;
    const int64_t refineInterval = 66'000'000LL;
    int64_t lastChange = 0;
    bool halfRate = false;
    int64_t lastSent = 0;
    uint32_t appliedKbps = m_sender.TargetBitrateKbps();
    EncodedFrame out;
    bool haveFrame = false;
    bool haveConverted = false;
    bool chainBroken = false;
    int64_t keyframeSuppressUntilNs = 0;
    int64_t socketRefusedProbeUntilNs = 0;

    while (m_running) {
        // A failed rebuild leaves no encoder: skip frames until one can be created, instead
        // of dereferencing the null it just assigned.
        if (!encoder) {
            if (!initAll()) {
                if (rc::NowNs() - lastInitFailLogNs > 10'000'000'000LL) {
                    lastInitFailLogNs = rc::NowNs();
                    RC_LOGW("DesktopStream %s: rebuild failed; retrying (failures %d)", m_monitor.id.c_str(),
                            initFailures + 1);
                }
                sleepRetry(initFailures++);
                continue;
            }
            initFailures = 0;
            appliedKbps = m_sender.TargetBitrateKbps();
            haveConverted = false;
            haveFrame = false;
        }
        const int64_t now = rc::NowNs();
        const bool allowRefine = m_active && !m_config.cheapEncode;
        const int64_t interval = (m_active ? frameInterval : frameInterval * 4) * (halfRate ? 2 : 1);
        int64_t waitNs = lastSent + interval - now;
        if (m_sender.WantsFrame()) {
            waitNs = 0;
        } else if (chainBroken) {
            waitNs = std::min<int64_t>(33'000'000, std::max<int64_t>(1'000'000, keyframeSuppressUntilNs - now));
        } else if (waitNs <= 0) {
            if (haveFrame) {
                waitNs = 0;
            } else if (allowRefine && now - lastChange < refineNs) {
                waitNs = std::max<int64_t>(1'000'000, lastSent + std::max(interval, refineInterval) - now);
            } else {
                waitNs = std::min<int64_t>(33'000'000, std::max<int64_t>(1'000'000, lastSent + idleInterval - now));
            }
        }
        waitNs = std::min<int64_t>(waitNs, 33'000'000);
        const UINT captureTimeoutMs = waitNs > 0 ? UINT((waitNs + 999'999) / 1'000'000) : 0u;
        const auto result = capture.Capture(captureTimeoutMs);
        if (result == DesktopCapture::Result::NewFrame) {
            haveFrame = true;
            lastChange = rc::NowNs();
        }
        if (!capture.HasDesktop() && rc::NowNs() - lastWake > 3'000'000'000LL) {
            input::WakeDisplays();
            lastWake = rc::NowNs();
        }
        if (result == DesktopCapture::Result::Lost || result == DesktopCapture::Result::Error) {
            m_sender.RequestKeyframe();
            if (!device || FAILED(device->GetDeviceRemovedReason())) {
                const HRESULT remHr = device ? device->GetDeviceRemovedReason() : DXGI_ERROR_DEVICE_REMOVED;
                RC_LOGW("DesktopStream %s: D3D11 device removed (0x%08lX); resetting encoder", m_monitor.id.c_str(),
                        static_cast<unsigned long>(remHr));
                encoder.reset();
                appliedKbps = 0;
                haveConverted = false;
                haveFrame = false;
            } else {
                rc::SleepMs(20);
            }
            continue;
        }
        const int64_t t = rc::NowNs();
        bool wanted = m_sender.WantsFrame();
        if (chainBroken && !wanted) {
            if (keyframeSuppressUntilNs > 0 && t < keyframeSuppressUntilNs) continue;
            m_sender.RequestKeyframe();
            wanted = true;
        }
        if (!wanted && t - lastSent < interval) continue;  // pace to target fps (never delay recovery/IDR)
        const bool stale = t - lastSent > idleInterval;
        const bool refining =
            allowRefine && t - lastChange < refineNs && t - lastSent >= std::max(interval, refineInterval);
        if (!haveFrame && !wanted && !stale && !refining) continue;
        const bool needConvert = haveFrame || !haveConverted;
        if (!haveFrame && !haveConverted) capture.Recompose();  // repeat last image (keyframe/recovery or heartbeat)
        haveFrame = false;

        const uint32_t target = m_sender.TargetBitrateKbps();
        const double bitsPerPixel = target * 1000.0 / (double(m_config.width) * m_config.height * safeFps);
        if (bitsPerPixel < 0.05) halfRate = true;
        else if (bitsPerPixel > 0.08) halfRate = false;
        // Keep encoder bitrate capped at target: halving frame cadence already increases per-frame
        // budget without overshooting the pacer (same invariant as VrStream).
        const uint32_t encoderKbps = target;
        if (encoderKbps != appliedKbps) {
            encoder->SetBitrate(encoderKbps);
            appliedKbps = encoderKbps;
        }
        const int64_t captureNs = t;
        if (needConvert) {
            if (!converter.Convert(ctx.Get(), capture.Output())) {
                m_sender.RequestKeyframe();
                if (!device || FAILED(device->GetDeviceRemovedReason())) {
                    const HRESULT remHr = device ? device->GetDeviceRemovedReason() : DXGI_ERROR_DEVICE_REMOVED;
                    RC_LOGW("DesktopStream %s: D3D11 device removed during convert (0x%08lX); resetting encoder",
                            m_monitor.id.c_str(), static_cast<unsigned long>(remHr));
                    encoder.reset();
                    appliedKbps = 0;
                    haveConverted = false;
                    haveFrame = false;
                } else {
                    rc::SleepMs(20);
                }
                continue;
            }
            ctx->Flush();
            haveConverted = true;
        }
        const bool keyframe = m_sender.BeginFrame(*encoder);
        const int64_t encStart = rc::NowNs();
        if (!encoder->Encode(converter.Output(), keyframe, out)) {
            RC_LOGW("Desktop encode failed; re-initializing");
            m_sender.RequestKeyframe();
            encoder.reset();
            appliedKbps = 0;
            haveConverted = false;
            continue;
        }
        const int64_t encEnd = rc::NowNs();
        const bool recovery = m_sender.TakeRecovery();
        rc::DesktopFrameMetadata meta{};
        meta.width = m_config.width;
        meta.height = m_config.height;
        meta.pcCaptureNs = captureNs;
        meta.pcEncodeEndNs = encEnd;
        const POINT cursor = capture.CursorPosition();
        meta.cursorX = cursor.x;
        meta.cursorY = cursor.y;
        if (!m_sender.Send(out, &meta, sizeof(meta), 0, rc::NsToMs(encEnd - encStart), recovery)) {
            const SendFailureKind fail = m_sender.LastSendFailure();
            if (fail == SendFailureKind::Stopping) break;
            chainBroken = true;
            if (fail == SendFailureKind::SocketRefused) {
                const int64_t failNow = rc::NowNs();
                if (rc::ShouldProbeSocketRefusedKeyframe(out.keyframe || recovery, failNow,
                                                         socketRefusedProbeUntilNs)) {
                    m_sender.RequestKeyframe();
                }
                keyframeSuppressUntilNs = failNow + rc::kSocketRefusedBackoffNs;
            } else if (fail == SendFailureKind::OversizeOrInvalid && out.keyframe) {
                encoder->OnOversizeKeyframe();
            }
            lastSent = t;
            rc::SleepMs(10);
        } else {
            if (out.keyframe || recovery) {
                chainBroken = false;
                keyframeSuppressUntilNs = 0;
            }
            lastSent = t;
        }
    }
}

}  // namespace rcs
