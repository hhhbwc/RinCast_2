#pragma once

#include <cmath>
#include <cstdio>
#include <cstring>
#include <vector>

#include "rc/audio_aec.h"

namespace rc {

inline bool RunAudioAecTests() {
    auto check = [](bool cond, const char* msg) -> bool {
        if (!cond) {
            std::fprintf(stderr, "[FAIL] audio_aec: %s\n", msg);
            return false;
        }
        return true;
    };

    bool ok = true;

    // 1. Mode parsing (default off).
    ok &= check(ParseMicAecMode(nullptr) == AecMode::Off, "null -> Off");
    ok &= check(ParseMicAecMode("") == AecMode::Off, "empty -> Off");
    ok &= check(ParseMicAecMode("0") == AecMode::Off, "0 -> Off");
    ok &= check(ParseMicAecMode("1") == AecMode::Auto, "1 -> Auto");
    ok &= check(ParseMicAecMode("2") == AecMode::ForceSoftware, "2 -> ForceSoftware");
    ok &= check(ParseMicAecMode("auto") == AecMode::Auto, "auto -> Auto");
    ok &= check(ParseMicAecMode("sw") == AecMode::ForceSoftware, "sw -> ForceSoftware");
    ok &= check(ParseMicAecMode("invalid") == AecMode::Off, "invalid -> Off");

    // 2. Status resolution & fallback matrix.
    {
        const AecStatus offSt = ResolveAecStatus(AecMode::Off, kAaudioInputPresetVoiceCommunication, true);
        ok &= check(!offSt.softwareRunning && offSt.swState == AecSwState::Off &&
                        offSt.sysState == AecSysState::Yes,
                    "Off never runs software AEC even when backend exists");

        const AecStatus autoSys = ResolveAecStatus(AecMode::Auto, kAaudioInputPresetVoiceCommunication, true);
        ok &= check(!autoSys.softwareRunning && autoSys.sysState == AecSysState::Yes &&
                        autoSys.swState == AecSwState::Off,
                    "Auto prefers system AEC and avoids double-AEC");

        const AecStatus autoFallNoop = ResolveAecStatus(AecMode::Auto, kAaudioInputPresetGeneric, false);
        ok &= check(!autoFallNoop.softwareRunning && autoFallNoop.sysState == AecSysState::No &&
                        autoFallNoop.swState == AecSwState::Noop,
                    "Auto + GENERIC without SW backend -> Noop fallback");

        const AecStatus autoFallActive = ResolveAecStatus(AecMode::Auto, kAaudioInputPresetUnspecified, true);
        ok &= check(autoFallActive.softwareRunning && autoFallActive.sysState == AecSysState::Unknown &&
                        autoFallActive.swState == AecSwState::Active,
                    "Auto + UNSPECIFIED with SW backend -> Active fallback");

        const AecStatus forceSw = ResolveAecStatus(AecMode::ForceSoftware, kAaudioInputPresetGeneric, true);
        ok &= check(forceSw.softwareRunning && forceSw.swState == AecSwState::Active,
                    "ForceSoftware runs SW backend");

        char tok[128] = {};
        FormatAecDiagToken(autoSys, tok, sizeof(tok));
        ok &= check(std::strcmp(tok, "aec=mode:auto,preset:vc,sys:yes,sw:off") == 0,
                    "FormatAecDiagToken auto/vc");
        FormatAecDiagToken(autoFallNoop, tok, sizeof(tok));
        ok &= check(std::strcmp(tok, "aec=mode:auto,preset:gen,sys:no,sw:noop") == 0,
                    "FormatAecDiagToken auto/gen/noop");
    }

    // 3. SPSC AecFarEndRing: stereo downmix, wrap-around, underrun zero-pad, overrun count.
    {
        AecFarEndRing ring;
        const int16_t stereo[4] = {16384, -16384, 32767, 32767};
        ok &= check(ring.PushStereoInterleavedInt16(stereo, 2) == 2, "push 2 stereo frames");
        float out[4] = {9.f, 9.f, 9.f, 9.f};
        ok &= check(ring.PopMono(out, 4) == 2, "pop returns available count");
        ok &= check(std::fabs(out[0]) < 1e-4f, "cancel L+R=0");
        ok &= check(std::fabs(out[1] - (32767.f / 32768.f)) < 1e-4f, "full-scale mono average");
        ok &= check(out[2] == 0.f && out[3] == 0.f, "underrun tail zero-padded");

        std::vector<float> big(AecFarEndRing::kCapacity + 128, 0.25f);
        const size_t pushed = ring.PushMono(big.data(), big.size());
        ok &= check(pushed == AecFarEndRing::kCapacity && ring.OverrunCount() == 128,
                    "overrun drops excess and counts accurately");
    }

    // 4. Pure-function NCC delay estimation on synthetic 480-sample frame with 37-sample lag.
    {
        constexpr size_t kN = 480;
        constexpr size_t kTrueLag = 37;
        std::vector<float> farSig(kN, 0.f);
        std::vector<float> nearSig(kN, 0.f);
        for (size_t i = 0; i < kN; ++i) {
            // Broadband deterministic pseudo-speech excitation.
            farSig[i] = 0.5f * std::sin(0.13f * float(i)) + 0.3f * std::cos(0.41f * float(i) + 0.7f) +
                     0.2f * std::sin(0.89f * float(i));
        }
        for (size_t i = kTrueLag; i < kN; ++i) {
            nearSig[i] = 0.6f * farSig[i - kTrueLag];
        }
        const AecDelayEstimate est = EstimateAecDelaySamples(nearSig.data(), farSig.data(), kN, 96);
        ok &= check(est.lagSamples == kTrueLag && est.correlation > 0.99f,
                    "NCC recovers exact synthetic echo lag");
    }

    // 5. Geigel double-talk detector & ERLE dB & NullAecProcessor passthrough.
    {
        const float farSig[4] = {0.8f, -0.6f, 0.4f, -0.2f};
        const float echoOnly[4] = {0.2f, -0.15f, 0.1f, -0.05f};
        const float doubleTalk[4] = {0.7f, -0.15f, 0.1f, -0.05f};
        ok &= check(!DetectDoubleTalkGeigel(echoOnly, farSig, 4, 0.5f), "echo-only -> no double-talk");
        ok &= check(DetectDoubleTalkGeigel(doubleTalk, farSig, 4, 0.5f), "nearSig+farSig -> double-talk");

        const float residual[4] = {0.02f, -0.015f, 0.01f, -0.005f};
        const float erle = ComputeErleDb(echoOnly, residual, 4);
        ok &= check(std::fabs(erle - 20.f) < 0.1f, "10x amplitude reduction -> ~20 dB ERLE");

        NullAecProcessor nullAec;
        float buf[4] = {0.2f, -0.15f, 0.1f, -0.05f};
        nullAec.ProcessFrame(buf, farSig, 4);
        ok &= check(std::memcmp(buf, echoOnly, sizeof(buf)) == 0, "NullAecProcessor byte-identical");
    }

    return ok;
}

}  // namespace rc

