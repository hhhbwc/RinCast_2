// The settings -> stream-config synthesis, exposed as pure functions
// (TASK-COMBO-SWEEP-2026-11-21). The bodies are moved VERBATIM out of
// ClientSession::StartVr / StartDesktop / ChooseCodec / RunAutoTune: no store,
// no bridge, no logging, no device - the session keeps the I/O and the logs,
// everything that decides the config lives here so the offline core tests can
// sweep every switch combination. Header-only: no link dependency for the
// test target, exactly like the constexpr helpers in settings.h.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>

#include "../settings.h"
#include "rc/settings_bounds.h"
#include "../session/client_session.h"  // ClientCaps, ClientStreamSettings
#include "desktop_stream.h"
#include "foveator.h"
#include "rc/stream_profile.h"
#include "vr_stream.h"

namespace rcs {

// Moved verbatim from client_session.cpp's anonymous namespace so both the
// session and the offline sweep share one definition.
inline uint32_t Align(uint32_t v, uint32_t a) {
    if (a == 0) return v;
    const uint64_t rounded = (uint64_t(v) + uint64_t(a) / 2) / a * a;
    const uint64_t clamped = std::max<uint64_t>(a, rounded);
    return clamped > UINT32_MAX ? (UINT32_MAX / a * a) : static_cast<uint32_t>(clamped);
}

// Single source of truth for VR stream refresh rate resolution:
// 1. Plausible requested rate: use it if supported (or list empty), else supportedRates.back().
// 2. Unset/invalid requested rate: prefer the device's real enumerated rate (supportedRates.back()).
// 3. Only when both are unavailable, fall back to a safe non-zero default (72 Hz).
inline float ResolveVrRefreshRate(float requested, const std::vector<float>& supportedRates,
                                  float fallback = 72.0f) {
    auto lastPlausible = [&]() -> float {
        for (auto it = supportedRates.rbegin(); it != supportedRates.rend(); ++it) {
            if (rc::PlausibleRefreshRate(*it)) return *it;
        }
        return 0.0f;
    };
    if (rc::PlausibleRefreshRate(requested)) {
        if (supportedRates.empty() ||
            std::find(supportedRates.begin(), supportedRates.end(), requested) != supportedRates.end())
            return requested;
        const float best = lastPlausible();
        return best > 0.0f ? best : requested;
    }
    const float best = lastPlausible();
    if (best > 0.0f) return best;
    return rc::PlausibleRefreshRate(fallback) ? fallback : 72.0f;
}

inline float QualityScale(const std::string& q) {
    if (q == "low") return 0.6f;
    if (q == "medium") return 0.75f;
    if (q == "ultra") return 1.0f;
    if (q == "godlike") return 1.2f;
    return 0.9f;  // high
}

// The streamer-side codec resolution, moved verbatim from ClientSession::ChooseCodec.
// The caller keeps providing the live caps snapshots and the resolved preference
// (a "auto" headset choice resolves against the PC's saved codec before this call).
inline rc::VideoCodec ChooseStreamCodec(const EncoderCaps& enc, const ClientCaps& dec, bool tenBit,
                                        const std::string& pref) {
    auto ok = [&](rc::VideoCodec c, bool requireTenBit) {
        switch (c) {
            case rc::VideoCodec::H264: return enc.h264 && dec.h264 && !requireTenBit;
            case rc::VideoCodec::HEVC: return enc.hevc && dec.hevc && (!requireTenBit || (enc.hevc10 && dec.hevc10));
            case rc::VideoCodec::AV1: return enc.av1 && dec.av1 && (!requireTenBit || (enc.av110 && dec.av110));
        }
        return false;
    };
    if (pref == "av1" && ok(rc::VideoCodec::AV1, tenBit)) return rc::VideoCodec::AV1;
    if (pref == "h264" && (enc.h264 && dec.h264)) return rc::VideoCodec::H264;
    if (pref == "hevc" && ok(rc::VideoCodec::HEVC, tenBit)) return rc::VideoCodec::HEVC;
    // Auto: HEVC is the best latency/quality trade-off on Quest; AV1 when HEVC is missing.
    if (ok(rc::VideoCodec::HEVC, tenBit)) return rc::VideoCodec::HEVC;
    if (ok(rc::VideoCodec::AV1, tenBit)) return rc::VideoCodec::AV1;
    // When 10-bit is requested but the headset/GPU only supports 8-bit HEVC/AV1 (e.g. Neo 2),
    // prefer 8-bit HEVC/AV1 over dropping all the way down to H.264.
    if (tenBit) {
        if (pref == "av1" && ok(rc::VideoCodec::AV1, false)) return rc::VideoCodec::AV1;
        if (pref == "hevc" && ok(rc::VideoCodec::HEVC, false)) return rc::VideoCodec::HEVC;
        if (ok(rc::VideoCodec::HEVC, false)) return rc::VideoCodec::HEVC;
        if (ok(rc::VideoCodec::AV1, false)) return rc::VideoCodec::AV1;
    }
    return rc::VideoCodec::H264;
}

// What StartVr synthesizes. The coded sizes are what the kStreamConfig message
// tells the headset (ROUND18 L2-FIX2): one value feeds the foveation metadata,
// the coded-size hint and the log.
struct VrStreamBuild {
    VrStreamConfig cfg;
    uint32_t codedEyeWidth = 0;   // encoded PER-EYE width
    uint32_t codedEyeHeight = 0;  // encoded PER-EYE height
    // TASK-CAPS-GUARD: true when the resolved H264 stream exceeded NVENC's 4096 px
    // full-frame width and was rebuilt on HEVC; h264RejectedWidth is the full-frame
    // width the H264 build would have produced (the session logs it).
    bool h264WidthFallback = false;
    uint32_t h264RejectedWidth = 0;
};

// Deterministic multi-slice / RPI gate (replaces inline check; preserves maxFpsAtMaxRes == 0u guard).
inline uint8_t ResolveEffectiveSlices(bool vrSlicedEncoding, bool rpiActive, bool allowMultiSlice,
                                      uint32_t maxFpsAtMaxRes, uint32_t bitrateKbps, rc::VideoCodec codec) {
    if (vrSlicedEncoding && !rpiActive && allowMultiSlice && maxFpsAtMaxRes == 0u && bitrateKbps >= 40000u)
        return codec == rc::VideoCodec::AV1 ? 2u : 4u;
    return 1u;
}

// P1-1: whether reference-picture invalidation (RPI) may be advertised to the encoder for this
// session. Whitelist only: H264 never (Android decoder frame-number gap issues); the PC backend
// must report the driver capability; the decoder stack must be Codec2 (Unknown/LegacyOmx/V4l2
// stay off so old headsets keep the legacy multi-slice path byte-for-byte); Android SDK <= 29
// stays off (same legacy-OMX-era cohort as allowMultiSlice). AMF/MF never report the capability,
// so they land here as false through the encoder-caps default.
inline bool ResolveRpiActive(const EncoderCaps& enc, const ClientCaps& dec, rc::VideoCodec codec) {
    if (codec == rc::VideoCodec::H264) return false;
    // RPI is reported per codec GUID: read the capability for the codec actually requested.
    const bool codecRpi = (codec == rc::VideoCodec::AV1) ? enc.av1Rpi : enc.hevcRpi;
    if (!codecRpi) return false;
    if (dec.decoderStack != rc::DecoderStack::Codec2) return false;
    if (dec.androidSdk > 0 && dec.androidSdk <= 29) return false;
    return true;
}

// Unified 80% / 100% / 150% resolution contract (Phase 1).
struct ResolutionPlan {
    uint32_t renderW = 0, renderH = 0;  // s==1.0f ? P : Align(P * s, 32)
    uint32_t encodeW = 0, encodeH = 0;  // bounded by E_cap(f) when safeEncodePxPerSec > 0
    float autoPeriphery = 1.0f;         // 1.0f when R_eff <= E_cap (skip Squeeze)
    float clientUpscale = 1.0f;         // 1.25f on 80% tier
    bool pcSsaaDownsample = false;      // true on 150% tier when R_eff > E_cap (bypasses geometry foveation)
};

inline ResolutionPlan ComputeResolutionPlan(uint32_t panelW, uint32_t panelH, float scale, float fps,
                                            uint64_t safeEncodePxPerSec, float foveaSize,
                                            uint32_t maxFpsAtMaxRes = 0) {
    ResolutionPlan plan{};
    if (panelW == 0 || panelH == 0) return plan;
    const float s = (std::isfinite(scale) && scale > 0.05f) ? scale : 1.0f;
    const bool native = std::fabs(s - 1.0f) < 1e-4f;
    plan.renderW = native ? panelW : Align(static_cast<uint32_t>(std::lround(double(panelW) * double(s))), 32u);
    plan.renderH = native ? panelH : Align(static_cast<uint32_t>(std::lround(double(panelH) * double(s))), 32u);
    plan.encodeW = plan.renderW;
    plan.encodeH = plan.renderH;
    if (s <= 0.85f) plan.clientUpscale = 1.25f;

    const double rEff = std::sqrt(double(plan.renderW) * double(plan.renderH));
    double eCap = 0.0;
    if (safeEncodePxPerSec > 0 && std::isfinite(fps) && fps > 0.0f) {
        const double rawCap = std::sqrt(double(safeEncodePxPerSec) / (2.0 * double(fps)));
        eCap = std::max(64.0, std::floor(rawCap / 16.0) * 16.0);
    }

    if (s >= 1.20f) {
        plan.autoPeriphery = 1.0f;
        if (eCap > 0.0 && rEff > eCap + 1e-3) {
            plan.pcSsaaDownsample = true;
            const double ratio = eCap / rEff;
            plan.encodeW = Align(static_cast<uint32_t>(std::lround(double(plan.renderW) * ratio)), 16u);
            plan.encodeH = Align(static_cast<uint32_t>(std::lround(double(plan.renderH) * ratio)), 16u);
        }
    } else if (eCap > 0.0 && rEff <= eCap + 1e-3) {
        plan.autoPeriphery = 1.0f;
    } else if (eCap > 0.0) {
        plan.autoPeriphery =
            Foveator::AutoPeripheryForResolution(plan.renderW, plan.renderH, foveaSize, fps, safeEncodePxPerSec, maxFpsAtMaxRes);
        if (plan.autoPeriphery < 0.999f) {
            plan.encodeW = Foveator::EncodedSize(plan.renderW, foveaSize, plan.autoPeriphery);
            plan.encodeH = Foveator::EncodedSize(plan.renderH, foveaSize, plan.autoPeriphery);
        }
    }
    return plan;
}

// Moved verbatim from ClientSession::StartVr (the VrStreamConfig fill block).
// `autoscalePct` is the L7 ladder's current Pct() (the session reads it under its
// mutex); `match` is StartVr's own st.matchSteamVr && !slowPath.
inline VrStreamBuild BuildVrStreamConfig(const Settings& pc, const ClientStreamSettings& st,
                                         rc::VideoCodec codec, bool slowPath, bool match, int autoscalePct,
                                         uint32_t eyeWidth, uint32_t eyeHeight, float fps,
                                         uint32_t maxFpsAtMaxRes = 0, bool externalEyesActive = false,
                                         uint64_t safeEncodePxPerSec = 0, bool rpiActive = false,
                                         bool allowMultiSlice = true, bool pcSsaaDownsample = false) {
    VrStreamBuild out;
    VrStreamConfig& cfg = out.cfg;
    cfg.codec = codec;
    cfg.tenBit = st.tenBit && codec != rc::VideoCodec::H264;
    cfg.eyeWidth = eyeWidth;
    cfg.eyeHeight = eyeHeight;
    cfg.fps = rc::PlausibleRefreshRate(fps) ? fps : 72.0f;
    const double rawKbps =
        static_cast<double>(rcs::EffectiveVrBitrate(pc.vrBitrateMbps, st.vrBitrateMbps, pc.pcBitrateWins)) * 1000.0;
    cfg.bitrateKbps = std::isfinite(rawKbps)
                          ? static_cast<uint32_t>(std::clamp(rawKbps, 0.0, static_cast<double>(UINT32_MAX)))
                          : 0u;
    if (slowPath) cfg.bitrateKbps = std::min<uint32_t>(cfg.bitrateKbps, 60000);
    cfg.fecPercent = slowPath ? std::max(pc.fecPercent, 12) : pc.fecPercent;
    // PLAN-pacing-fix WP2b: the legacy "pace = true" made the pacer follow the guard's
    // cap, which self-locked. The user's ceiling drives the pacer now, and a frame
    // leaves within its own frame period. A remote path keeps the legacy.
    if (slowPath || pc.videoPacingMode == 2) cfg.pacingMode = 2;
    else if (pc.videoPacingMode == 1) cfg.pacingMode = 1;
    else cfg.pacingMode = 3;  // burst: the LAN default
    cfg.pace = cfg.pacingMode != 1;
    cfg.adaptive = slowPath || (st.adaptiveBitrate && pc.adaptiveBitrate);
    cfg.profile = rc::ProfileFromId(pc.streamProfile);
    // ROUND18 L2: the user's encode scale overrides the profile's value (both 1.0
    // today). 0 = follow the profile. The percentage is stored as an int for the UI.
    cfg.encodeScale = pc.encodeScalePct > 0 ? rc::ClampEncodeScale(pc.encodeScalePct / 100.0f)
                                            : rc::ProfileParams(cfg.profile).encodeScale;
    // ROUND19 T3: the autoscale ladder multiplies the base above (never raises it);
    // the level survives until the user's manual reset. The frame size itself still
    // comes out of ScaledEncodeSize, the one formula shared with the foveation config.
    if (pc.l7Autoscale || pc.encodeScalePct == 0) {
        cfg.encodeScale = rc::ClampEncodeScale(cfg.encodeScale * autoscalePct / 100.0f);
    }
    // ROUND20 L17: the headset's force_encode_scale debug switch overrides the composed
    // scale when armed (a diagnostics switch, not a user setting).
    if (st.debugEncodeScalePct > 0)
        cfg.encodeScale = rc::ClampEncodeScale(st.debugEncodeScalePct / 100.0f);
    if (slowPath) cfg.startBitrateKbps = std::min<uint32_t>(cfg.bitrateKbps, 12000);
    // QP map is the user's own switch, just like two-pass. When geometric foveation squeeze
    // (job.foveated) is also active, vr_stream.cpp maps the squeezed CTU grid dynamically
    // via SetDynamicFoveation so both tracks stack coherently on the same frame.
    cfg.foveated = pc.foveatedEncoding;
    cfg.adaptiveQuant = pc.adaptiveQuantization;
    // Two-pass is the user's own switch, never forced by a profile. The Best-picture
    // profile used to turn it on by itself (and the page greyed it out), which
    // surprised users who had deliberately left it off; the user decides.
    cfg.twoPass = pc.twoPassEncoding;
    // Devices with a measured OMX decode ceiling (e.g. PICO 4 / Neo 2) can corrupt top/slice
    // boundaries under multi-slice HEVC at >4K; keep single-slice there.
    cfg.sliceCount = ResolveEffectiveSlices(pc.vrSlicedEncoding, rpiActive, allowMultiSlice,
                                            maxFpsAtMaxRes, cfg.bitrateKbps, codec);
    // A86b: CBR is a plain independent opt-in switch, never a side effect of the
    // tier auto happens to be on (that coupling oscillated - see settings.h).
    cfg.cappedVbr = !rcs::QualityProfileCbr(pc.qualityProfileCbr);
    cfg.fillMode = pc.fillMode;
    cfg.motionField = st.frameGeneration;
    // ROUND18 L2-FIX2: the real encoded PER-EYE size after encodeScale. One value
    // feeds the foveation metadata, the coded-size hint and the log, so the headset
    // can never undo foveation with a different density than the encoder used.
    // Start from the plain (un-foveated) base; the foveated block overrides it.
    const uint32_t fullEyeW = cfg.eyeWidth <= UINT32_MAX / 2 ? cfg.eyeWidth * 2 : UINT32_MAX;
    const uint32_t stereoFullW = std::max<uint32_t>(4u, rc::ScaledEncodeSize(fullEyeW, cfg.encodeScale) & ~3u);
    uint32_t codedEyeW = stereoFullW / 2;
    uint32_t codedEyeH = rc::ScaledEncodeSize(cfg.eyeHeight, cfg.encodeScale);
    const bool externalEyes = pc.externalEyeTracking && externalEyesActive;
    // Task 4.2 fix: the foveation switches (headset gaze toggle / PC foveated-encoding
    // switch) are the sole masters of whether foveation is active - external eye
    // tracking only supplies the gaze coordinates (effectiveEyesTracked below). The old
    // `|| externalEyes` locked foveation on whenever a tracker was running: users could
    // turn off both foveation switches and the stream stayed foveated at 1040x1040.
    const bool effectiveFoveate = (st.gazeFoveation || pc.foveatedEncoding) && !pcSsaaDownsample;
    if (pcSsaaDownsample) cfg.foveated = false;
    const bool effectiveEyesTracked = st.eyesTracked || externalEyes;
    if (effectiveFoveate) {
        const float defaultFovea = effectiveEyesTracked ? Foveator::kFoveaSize : Foveator::kFixedFoveaSize;
        const float reqFovea = (std::isfinite(st.foveaSize) && st.foveaSize > 0.01f) ? st.foveaSize : pc.foveaSize;
        const bool manualFovea = std::isfinite(reqFovea) && reqFovea > 0.05f && reqFovea <= 1.0f;
        cfg.foveaSize = manualFovea ? reqFovea : defaultFovea;
        // A86b: foveation no longer follows a (now invisible) rung; apply profile floor only on Auto.
        if (!manualFovea) cfg.foveaSize = QualityProfileFoveaFor(cfg.foveaSize);
        const float reqPeriphery =
            (std::isfinite(st.foveaPeriphery) && st.foveaPeriphery > 0.01f) ? st.foveaPeriphery : pc.foveaPeriphery;
        const bool manualPeriphery = std::isfinite(reqPeriphery) && reqPeriphery > 0.05f;
        const float autoPeriphery =
            safeEncodePxPerSec > 0
                ? Foveator::AutoPeripheryForResolution(cfg.eyeWidth, cfg.eyeHeight, cfg.foveaSize, cfg.fps,
                                                       safeEncodePxPerSec, maxFpsAtMaxRes)
                : Foveator::AutoPeriphery(cfg.foveaSize, cfg.fps, maxFpsAtMaxRes);
        const float chosenPeriphery = manualPeriphery ? reqPeriphery : autoPeriphery;
        cfg.foveaPeripheryRequested = std::isfinite(chosenPeriphery) ? chosenPeriphery : autoPeriphery;
        if (!manualPeriphery && autoPeriphery >= 0.999f) {
            // 80% / within-budget Auto path: skip Foveator::Squeeze so 1:1 is not re-squeezed
            // and BuildAutoTuneInput::foveaOn accurately reports false. A 1:1 no-squeeze auto
            // tier has no geometric fovea, so the QP-delta map is dropped too: keeping it would
            // only impose the 32x32 CTU limit / AQ6 / per-frame map upload, and this mirrors
            // the pcSsaaDownsample bypass below.
            cfg.foveated = false;
            cfg.foveaPeriphery = 1.0f;
            cfg.foveatedEyeWidth = 0;
            cfg.foveatedEyeHeight = 0;
        } else if (manualPeriphery && std::isfinite(chosenPeriphery) && chosenPeriphery >= 0.999f) {
            // Manual 1:1, symmetric to the auto branch: the user picked a full (near-top)
            // periphery, so there is no squeeze to apply. Dropping the QP-delta map flag
            // mirrors the auto 1:1 path; foveatedSqueeze / foveatedQp split stays r34.
            cfg.foveated = false;
            cfg.foveaPeriphery = 1.0f;
            cfg.foveatedEyeWidth = 0;
            cfg.foveatedEyeHeight = 0;
        } else {
            const float periphery = std::isfinite(chosenPeriphery)
                                        ? std::clamp(chosenPeriphery, rc::bounds::kFoveaPeripheryMin,
                                                     rc::bounds::kFoveaPeripheryMax)
                                        : rc::bounds::kFoveaPeripheryMin;
            // P1-2 known limitation: while geometric foveation squeeze is active,
            // encodeScale stays locked to 1.0. Foveator::EncodedSize and the headset's
            // foveated projection/reprojection assume the squeezed eye buffer is never
            // additionally scaled; lifting the lock needs a cross-end projection change
            // and real-device A/B verification, not a config-only edit.
            // TODO(P1-2): derive foveated viewport matrices for encodeScale != 1.0 across
            // both ends and re-enable user encodeScalePct in geometric foveation mode.
            cfg.encodeScale = 1.0f;
            cfg.foveaPeriphery = periphery;
            cfg.foveatedEyeWidth = Foveator::EncodedSize(cfg.eyeWidth, cfg.foveaSize, periphery);
            cfg.foveatedEyeHeight = Foveator::EncodedSize(cfg.eyeHeight, cfg.foveaSize, periphery);
            codedEyeW = cfg.foveatedEyeWidth;
            codedEyeH = cfg.foveatedEyeHeight;
        }
    }
    // (a scaled frame cannot carry foveation: the sizes above already hold the plain
    // scaled size and foveatedEyeWidth/Height stay 0 - vr_stream.cpp's else branch.
    // With foveation on the scale is pinned to 1.0 above, so this stays true through
    // autoscale dips.)
    out.codedEyeWidth = codedEyeW;
    out.codedEyeHeight = codedEyeH;
    return out;
}

// TASK-CAPS-GUARD: NVENC's H264 tops out at a 4096 px full-frame width - larger
// frames fail encoder init ("Frame Dimension greater than the maximum supported
// value", measured on the A14 matrix; the MF fallback fails the same way), so a
// session built on such a config never comes up. When the synthesized H264 config
// would exceed it, re-resolve the codec exactly like ChooseCodec's caps fallback
// (HEVC next, the same ok(HEVC) rule) and rebuild from the same inputs: HEVC's own
// limit is 8192, so the tier the user asked for survives. Nothing else moves - the
// rebuild re-derives every field with the rule it always used, tenBit included.
// When HEVC itself is not resolvable (caps / tenBit), the config is returned as-is
// and the encoder init reports the real problem; the fallback only ever acts on a
// path that would otherwise have failed. The caller logs it (this header stays
// log-free), hence h264WidthFallback / h264RejectedWidth.
inline VrStreamBuild BuildVrStreamConfigGuarded(const Settings& pc, const ClientStreamSettings& st,
                                                rc::VideoCodec codec, bool slowPath, bool match, int autoscalePct,
                                                uint32_t eyeWidth, uint32_t eyeHeight, float fps,
                                                const EncoderCaps& enc, const ClientCaps& dec,
                                                bool externalEyesActive = false,
                                                uint64_t safeEncodePxPerSec = 0) {
    const bool allowMultiSlice =
        dec.decoderStack != rc::DecoderStack::LegacyOmx && !(dec.androidSdk > 0 && dec.androidSdk <= 29);
    const bool rpiActive = ResolveRpiActive(enc, dec, codec);
    VrStreamBuild out = BuildVrStreamConfig(pc, st, codec, slowPath, match, autoscalePct, eyeWidth, eyeHeight, fps,
                                            dec.maxFpsAtMaxRes, externalEyesActive, safeEncodePxPerSec, rpiActive, allowMultiSlice);
    if (out.cfg.codec == rc::VideoCodec::HEVC && (!enc.hevc10 || !dec.hevc10)) out.cfg.tenBit = false;
    else if (out.cfg.codec == rc::VideoCodec::AV1 && (!enc.av110 || !dec.av110)) out.cfg.tenBit = false;
    const uint64_t fullWidth64 = uint64_t(out.codedEyeWidth) * 2;  // the side-by-side frame the encoder is asked for
    if (out.cfg.codec == rc::VideoCodec::H264 && fullWidth64 > 4096 && enc.hevc && dec.hevc) {
        out = BuildVrStreamConfig(pc, st, rc::VideoCodec::HEVC, slowPath, match, autoscalePct, eyeWidth, eyeHeight, fps,
                                  dec.maxFpsAtMaxRes, externalEyesActive, safeEncodePxPerSec,
                                  ResolveRpiActive(enc, dec, rc::VideoCodec::HEVC), allowMultiSlice);
        if (!enc.hevc10 || !dec.hevc10) out.cfg.tenBit = false;
        out.h264WidthFallback = true;
        out.h264RejectedWidth =
            fullWidth64 > UINT32_MAX ? UINT32_MAX : static_cast<uint32_t>(fullWidth64);
    }
    return out;
}

// The desktop stream's fps: the headset's pick, else the PC's, else the panel
// refresh; clamped. Moved verbatim from ClientSession::StartDesktop.
inline float ResolveDesktopFps(const Settings& pc, const ClientStreamSettings& st) {
    float fps = st.desktopFps > 0 ? float(st.desktopFps) : (pc.desktopFps > 0 ? float(pc.desktopFps) : st.refreshRate);
    if (!std::isfinite(fps)) fps = 60.f;
    return std::clamp(fps, 30.f, 120.f);
}

// One monitor's desktop stream config. Moved verbatim from ClientSession::StartDesktop
// (the per-monitor fill; the monitor selection, stream ids and stream creation stay
// in the session). `vrInFlight` is the session's m_vr != nullptr, `monitorCount` the
// number of selected monitors (the slow-path start bitrate splits across them).
inline DesktopStreamConfig BuildDesktopStreamConfig(const Settings& pc, const ClientStreamSettings& st,
                                                    rc::VideoCodec codec, bool slowPath, bool vrInFlight,
                                                    const MonitorInfo& mon, double totalPixels, int monitorCount,
                                                    const ClientCaps& caps) {
    const int totalMbps = std::max(0, st.desktopBitrateMbps > 0 ? st.desktopBitrateMbps : pc.desktopBitrateMbps);
    const uint32_t codecMaxDim = codec == rc::VideoCodec::H264 ? 4096u : 8192u;
    const uint32_t maxW = caps.maxDecodeWidth > 0 ? std::min<uint32_t>(caps.maxDecodeWidth, codecMaxDim) : codecMaxDim;
    const uint32_t maxH = caps.maxDecodeHeight > 0 ? std::min<uint32_t>(caps.maxDecodeHeight, codecMaxDim) : codecMaxDim;
    const uint32_t maxEvenW = std::max<uint32_t>(2u, maxW & ~1u);
    const uint32_t maxEvenH = std::max<uint32_t>(2u, maxH & ~1u);
    DesktopStreamConfig cfg;
    cfg.cheapEncode = vrInFlight;  // VR in flight: the desktop skips two-pass
    cfg.codec = codec;
    const bool clientTenBitOk = (codec == rc::VideoCodec::HEVC && caps.hevc10) ||
                                (codec == rc::VideoCodec::AV1 && caps.av110);
    cfg.tenBit = st.tenBit && clientTenBitOk;
    const double w = mon.width > 0 ? double(mon.width) : 2.0;
    const double h = mon.height > 0 ? double(mon.height) : 2.0;
    double scale = 1.0;
    if (pc.desktopMaxHeight > 0 && h > pc.desktopMaxHeight) scale = pc.desktopMaxHeight / h;
    scale = std::min({scale, double(maxEvenW) / w, double(maxEvenH) / h});
    if (!std::isfinite(scale) || scale < 0.0) scale = 0.0;
    const double scaledW = std::clamp(w * scale, 0.0, double(maxEvenW));
    const double scaledH = std::clamp(h * scale, 0.0, double(maxEvenH));
    cfg.width = std::min<uint32_t>(Align(static_cast<uint32_t>(scaledW), 2), maxEvenW);
    cfg.height = std::min<uint32_t>(Align(static_cast<uint32_t>(scaledH), 2), maxEvenH);
    cfg.fps = ResolveDesktopFps(pc, st);
    const uint32_t safeMonitorCount = monitorCount > 0 ? static_cast<uint32_t>(monitorCount) : 1u;
    const double pixelShare = (std::isfinite(totalPixels) && totalPixels > 0.0 && mon.width > 0 && mon.height > 0)
                                  ? (double(mon.width) * double(mon.height) / totalPixels)
                                  : (1.0 / double(safeMonitorCount));
    const double rawBitrateKbps = double(totalMbps) * 1000.0 * pixelShare;
    cfg.bitrateKbps = std::isfinite(rawBitrateKbps)
                          ? static_cast<uint32_t>(std::clamp(rawBitrateKbps, 5000.0, double(UINT32_MAX)))
                          : 5000u;
    // Internet paths lose packets and have no retransmissions: recover more of them locally.
    cfg.fecPercent = slowPath ? std::max(pc.fecPercent, 12) : pc.fecPercent;
    // The desktop stream keeps the legacy pacing for now (PLAN-pacing-fix §7).
    cfg.pace = true;
    cfg.adaptiveQuant = pc.adaptiveQuantization;
    // Over the internet a fixed bitrate only fills queues or loses frames: always adapt.
    cfg.adaptive = slowPath || (st.adaptiveBitrate && pc.adaptiveBitrate);
    cfg.profile = rc::ProfileFromId(pc.streamProfile);
    // Over the internet the upload is often far below the LAN bitrate: start low and
    // let the bitrate control find what the path carries, instead of filling queues.
    if (slowPath)
        cfg.startBitrateKbps = std::min<uint32_t>(cfg.bitrateKbps, std::max<uint32_t>(3000u, 8000u / safeMonitorCount));
    return cfg;
}

// The decision layer's per-session input, moved verbatim from
// ClientSession::RunAutoTune (the AutoTuneInput fill).
//
// A84b §3 (TASK-A84b): the `pcOwnsProfile` parameter this took is GONE. It used to
// pin in.profileId to 0 whenever the PC did not own the synced streamProfile key,
// which is PLAN-AUTO-TUNE's "a profile the headset owns is not auto's to move".
// A84 made that guard both unnecessary and wrong, and passing it `true` to keep the
// build compiling left a parameter nothing could turn off - the third state the
// card forbids. The evidence for deleting it rather than restoring the guard:
//   - the guard protected the headset's VALUE of the synced key, and auto can no
//     longer write that key at all: both profile actions move session state only
//     (ClientSession::m_autoProfileEff) and rebuild through OnStreamProfileChanged,
//     which only enqueues a restart (client_session.cpp). Whatever the headset last
//     sent stays in the settings file untouched;
//   - the headset's choice is not ignored either - it IS the input now. The PC
//     adopts a headset-owned streamProfile into its settings
//     (AdoptHeadsetOwnedSettings), and RunAutoTune feeds that same number as
//     AutoTuneInput::profileFloorId, so the headset's pick is the floor auto works
//     above and must climb back to;
//   - restoring the old form would switch the feature off on exactly the machine it
//     is for (the headset slider is the tuning surface since A85, so the PC does not
//     own the key there), and it would corrupt the rung: in.profileId is the RUNG
//     the live stream is built at, and 0 is a lie about it whenever the stream runs
//     at 1 or 2 - the climb would then step up from 0 and the cut would land on a
//     rung the stream is not at.
inline rc::AutoTuneInput BuildAutoTuneInput(const Settings& pc, const ClientStreamSettings& st,
                                             const VrStreamConfig& built,
                                             bool externalEyesActive = false) {
    rc::AutoTuneInput in;
    in.cbrOn = rcs::QualityProfileCbr(pc.qualityProfileCbr);
    const bool squeeze = built.foveatedEyeWidth > 0 && built.foveatedEyeHeight > 0;
    in.foveaOn = squeeze;
    // Effective eye availability is live: built-in headset eyes, or external eyes only when
    // externalEyeTracking is allowed AND external gaze is currently live (externalEyesActive).
    in.foveaPossible = st.gazeFoveation && (st.eyesTracked || (pc.externalEyeTracking && externalEyesActive));
    // A84b §3 above: `pc` is the EFFECTIVE snapshot (see ClientSession::RunAutoTune),
    // so this is the rung the live streams are built at - the only thing auto may move.
    in.profileId = pc.streamProfile;
    return in;
}

}  // namespace rcs

