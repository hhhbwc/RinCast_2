// ROUND32 H3 (review C-3): which headset this actually is, and what its video hardware can
// decode, as a pure table. Everything here is arithmetic on strings and integers so the offline
// tests (tools/headset-tests) can pin the precedence rules - which model string wins over which -
// without a device. The probing that feeds it lives in video_decoder.cpp.
//
// Two facts matter and they pull in opposite directions:
//   * the PC turns maxFpsAtMaxRes into encoding decisions (0 = "unknown", which buys multi-slice
//     HEVC and no fovea tightening: stream_config.h:167, foveator.h:39), so a wrong number is a
//     wrong picture, not just a wrong log line;
//   * the MediaCodecList probe (MainActivity.queryVideoDecoderCaps) already filters software and
//     alias components, so it is the authority on "does a decoder exist" - the table below only
//     *forbids* what the SoC demonstrably cannot do, and supplies the sizes/fps the probe is
//     silent about.
#pragma once

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <string>

namespace rv {

// Recognised headsets. Anything not on the list is `Unknown` and gets the generic conservative
// profile - generic conservative fallback: no invented per-device numbers.
enum class VrDevice : uint8_t {
    Unknown = 0,
    Quest1,      // monterey  - SD835 / Adreno 540, legacy OMX
    Quest2,      // hollywood - Snapdragon XR2 (Gen 1)
    Quest3,      // eureka    - Snapdragon XR2 Gen 2
    Quest3S,     // panther   - Snapdragon XR2 Gen 2
    QuestPro,    // seacliff  - Snapdragon XR2 (Gen 1)
    PicoNeo2,    // A7B10     - Snapdragon 845, legacy OMX, PVR backend
    PicoNeo3,    // A7H10     - Snapdragon XR2 (Gen 1)
    Pico4,            // Phoenix / A8110 - Snapdragon XR2 (Gen 1)
    Pico4Enterprise,  // A8110-E         - Snapdragon XR2 (Gen 1) + eye/face tracking
    Pico4Pro,         // A8110 Pro       - Snapdragon XR2 (Gen 1) + eye/face tracking
    Pico4Ultra,       // A9210           - Snapdragon XR2 Gen 2
    HtcFocus3,   //           - Snapdragon XR2 (Gen 1)
};

struct DeviceDecodeProfile {
    // What is reported to the PC as maxFpsAtMaxRes: the fps this device decodes at (or near) its
    // own panel size without a measurable stall. 0 = never established.
    int fpsHintAtMaxRes = 0;
    // The panel's fastest advertised refresh rate. Not sent to the PC today (the runtime's
    // xrEnumerateDisplayRefreshRatesFB/ANDROID is), recorded so the hint above can be sanity
    // checked against it, and used to catch a hint that exceeds the panel.
    int panelMaxFps = 0;
    // min()-enforced even when the probe says otherwise: verified ceilings (0 = don't enforce).
    int ceilingWidth = 0, ceilingHeight = 0;
    // Sizes used only when the MediaCodecList probe is unavailable (JNI failed, non-Android).
    int fallbackWidth = 8192, fallbackHeight = 4096;
    // The SoC has no AV1 hardware block: a listed component is an alias for a software decoder
    // or a vendor promise, and 10-bit HEVC would then come along with it. Forbid it.
    bool denyAv1 = false;
    bool denyHevc10 = false;
    // Single-slice encoding is forced on these (the legacy OMX path corrupts slice boundaries).
    bool legacyOmx = false;
    const char* name = "generic";
    // 0 = invented for safety, 1 = public spec sheet / vendor XML, 2 = measured on our own device.
    int confidence = 0;
};

inline std::string LowerAscii(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

// "Quest 3S" contains "Quest 3", "PICO 4 Ultra" contains "PICO 4", "A8110 Pro" contains "A8110":
// the matcher below is ordered special -> general, and these helpers keep that order readable.
inline bool TextHas(const std::string& lower, const char* needle) {
    return !lower.empty() && lower.find(needle) != std::string::npos;
}
inline bool TextIs(const std::string& lower, const char* exact) {
    return lower == exact;
}

// ro.product.model is the marketing name on retail units and a codename on Chinese domestic
// units; ro.product.device is the board codename; ro.product.name is the product codename.
// Any of the three may be empty, and a runtime may put the same string in several of them.
inline VrDevice RecognizeVrDevice(const std::string& model, const std::string& device,
                                  const std::string& product) {
    const std::string m = LowerAscii(model);
    const std::string d = LowerAscii(device);
    const std::string p = LowerAscii(product);
    const auto any = [&](const char* needle) { return TextHas(m, needle) || TextHas(d, needle) || TextHas(p, needle); };

    // --- PICO: Ultra before 4 (a "PICO 4 Ultra" string contains "pico 4"), Pro before plain.
    // A9210/A9211 are the Ultra's retail model numbers (PICO's own device table; the Enterprise
    // variant shares them) - confidence 1. "Project Swan" is deliberately NOT matched: it is the
    // Ultra's successor on PICO OS 6, whose silicon we have no facts about, so it stays generic.
    if ((any("pico") && (any("4 ultra") || any("4ultra"))) || TextIs(m, "pico4ultra") || any("pico ultra") ||
        any("picoultra") || any("a9210") || any("a9211"))
        return VrDevice::Pico4Ultra;
    if (any("neo 2") || any("neo2") || any("a7b10")) return VrDevice::PicoNeo2;
    if (any("neo 3") || any("neo3") || any("a7h10") || any("a6120") || any("a6150")) return VrDevice::PicoNeo3;
    if (any("pico 4 enterprise") || any("pico4 enterprise") || any("a8110-e")) return VrDevice::Pico4Enterprise;
    if (any("pico 4 pro") || any("pico4 pro") || any("a8110 pro") || any("a8120")) return VrDevice::Pico4Pro;
    if (any("pico 4") || any("pico4") || any("a8110") || (any("pico") && any("phoenix")) || TextIs(d, "phoenix") ||
        TextIs(p, "phoenix"))
        return VrDevice::Pico4;

    // --- Meta Quest: 3S before 3, and a bare "Quest" must not match "Quest 2".
    if (any("panther") || any("quest 3s") || any("quest3s")) return VrDevice::Quest3S;
    if (any("eureka") || any("quest 3") || any("quest3")) return VrDevice::Quest3;
    if (any("seacliff") || any("seabiscuit") || any("quest pro")) return VrDevice::QuestPro;
    if (any("hollywood") || any("quest 2") || any("quest2") || any("oculus quest 2")) return VrDevice::Quest2;
    if (any("monterey") || TextIs(m, "quest") || TextIs(m, "oculus quest")) return VrDevice::Quest1;

    // --- HTC: Focus 3 is the only one whose decode wall we care about (it is a phone-shaped
    // XR2 Gen 1 headset with no AV1 block). Cosmos/Vive XR Elite stay Unknown on purpose.
    if (any("focus 3") || any("focus3") || TextIs(m, "hf7") || TextIs(d, "hf7") || TextIs(p, "hf7"))
        return VrDevice::HtcFocus3;

    return VrDevice::Unknown;
}

inline const char* VrDeviceName(VrDevice v) {
    switch (v) {
        case VrDevice::Quest1: return "Quest 1";
        case VrDevice::Quest2: return "Quest 2";
        case VrDevice::Quest3: return "Quest 3";
        case VrDevice::Quest3S: return "Quest 3S";
        case VrDevice::QuestPro: return "Quest Pro";
        case VrDevice::PicoNeo2: return "PICO Neo 2";
        case VrDevice::PicoNeo3: return "PICO Neo 3";
        case VrDevice::Pico4: return "PICO 4";
        case VrDevice::Pico4Enterprise: return "PICO 4 Enterprise";
        case VrDevice::Pico4Pro: return "PICO 4 Pro";
        case VrDevice::Pico4Ultra: return "PICO 4 Ultra";
        case VrDevice::HtcFocus3: return "Vive Focus 3";
        case VrDevice::Unknown: break;
    }
    return "generic";
}

// The table. Sources and confidence per row; every number that is not confidence 2 belongs on the
// "needs a real device" list in FIX_R32_H_HEADSET_20261222.md.
//
// fpsHintAtMaxRes is 0 wherever a decode wall was never established - and 0 is not "couldn't be
// bothered to fill the cell": the PC turns a nonzero hint into single-slice encoding plus peripheral
// fovea tightening below the requested rate (stream_config.h:167, foveator.h:39). Inventing a number
// for a Codec2 machine would therefore take multi-slice parallel decoding away from it and soften
// its periphery for nothing. Only the legacy-OMX rows and the measured PICO 4 rows carry one, plus
// the one deliberate exception below: the Unknown row, where the machine's identity - and so whether
// multi-slice is safe on it - is exactly the thing that is unknown. See its comment.
inline DeviceDecodeProfile DecodeProfileFor(VrDevice v) {
    switch (v) {
        case VrDevice::Quest1:
            // SD835 / Adreno 540, Android 10-era OMX (legacyOmx, confidence 1; app.cpp low-end GPU
            // tier key includes "adreno 5" prefix so Adreno 540 still hits Low with no regression).
            // No AV1 hardware and no trust in its 10-bit path (confidence 1); 4096x2160 is what its
            // vendor media_codecs advertises for HEVC. 60 fps is the figure the pre-round-32 code
            // already reported for monterey (confidence 0: inherited from the Neo 2 class of part,
            // never measured here) - kept because an OMX pipeline is exactly what multi-slice hurts.
            return {60, 72, 4096, 2160, 4096, 2160, true, true, true, "Quest 1", 1};
        case VrDevice::Quest2:
            // Snapdragon XR2 (Gen 1): 8K30/4K120 HEVC claims from Qualcomm (confidence 1), no AV1
            // block (confidence 1). Codec2, so no fps hint: multi-slice stays on.
            return {0, 120, 0, 0, 8192, 4096, true, false, false, "Quest 2", 1};
        case VrDevice::Quest3:
        case VrDevice::Quest3S:
            // Snapdragon XR2 Gen 2 (Meta's own spec pages for both, and the 3S is the same SoC as
            // the 3): AV1 hardware decode present, so nothing is denied. No fps hint - a wall was
            // never measured, and this generation is the one that least needs one.
            return {0, 120, 0, 0, 8192, 4096, false, false, false,
                    v == VrDevice::Quest3 ? "Quest 3" : "Quest 3S", 1};
        case VrDevice::QuestPro:
            // Snapdragon XR2 (Gen 1) derivative, so AV1 is denied (confidence 1 - Meta's spec page
            // names XR2 Gen 1; if a future Horizon exposes a real AV1 block the probe line in the log
            // says so and this row changes). The task brief grouped the Pro with the Gen 2 parts; the
            // published spec disagrees, and the deny is the direction that cannot break a stream.
            return {0, 90, 0, 0, 8192, 4096, true, false, false, "Quest Pro", 1};
        case VrDevice::PicoNeo2:
            // Verified from a Neo 2 PUI 4.1.3 /vendor/etc/media_codecs.xml (SD845 OMX): 8-bit HEVC
            // only, 4096x2304, 2'073'600 macroblocks/s = 64 fps at 3840x2160 (confidence 2).
            return {60, 75, 4096, 2304, 4096, 2304, true, true, true, "PICO Neo 2", 2};
        case VrDevice::PicoNeo3:
            // Snapdragon XR2 (Gen 1), 1832x1920 panel at 72/90 Hz (confidence 1), no AV1.
            return {0, 90, 0, 0, 8192, 4096, true, false, false, "PICO Neo 3", 1};
        case VrDevice::Pico4:
            // MEASURED on our own PICO 4: HEVC at 2688x2688 could not hold more than ~45 fps
            // (confidence 2). XR2 Gen 1 panel 2160x2160 at 72/90 Hz.
            return {45, 90, 0, 0, 8192, 4096, true, false, false, "PICO 4", 2};
        case VrDevice::Pico4Enterprise:
            // Same silicon and panel as the PICO 4, unmeasured (confidence 0); ordered before
            // plain PICO 4 so A8110-E never inherits PICO 4's confidence-2 identity.
            return {45, 90, 0, 0, 8192, 4096, true, false, false, "PICO 4 Enterprise", 0};
        case VrDevice::Pico4Pro:
            // Same silicon and panel as the PICO 4, so the same measured wall (confidence 1:
            // inherited from the PICO 4 measurement, not reproduced on a Pro).
            return {45, 90, 0, 0, 8192, 4096, true, false, false, "PICO 4 Pro", 1};
        case VrDevice::Pico4Ultra:
            // Snapdragon XR2 Gen 2 + 2160x2160 at 90 Hz + Wi-Fi 7, AV1 encode/decode documented by
            // PICO (confidence 1). The old code pinned this machine to the PICO 4's 45 fps through a
            // `!strncmp(model, "PICO 4", 6)` prefix test - that is the bug this row exists for: the
            // Ultra gets no hint (0), so it keeps multi-slice like the Quest 3 does.
            return {0, 90, 0, 0, 8192, 4096, false, false, false, "PICO 4 Ultra", 1};
        case VrDevice::HtcFocus3:
            // Snapdragon XR2 (Gen 1), 2448x2448 at 72/90 Hz (confidence 1), no AV1 block.
            return {0, 90, 0, 0, 8192, 4096, true, false, false, "Vive Focus 3", 1};
        case VrDevice::Unknown:
            // Generic conservative: YVR, Magic Link, Play For Dream, PICO Space, whatever ships next.
            // This row is the one place a guess earns its keep: an unnamed machine may well be a
            // legacy OMX part, and single-slice is what protects those (stream_config.h:165), while
            // 60 under a 72/90 request lets the fovea solver take the weight off a device whose
            // ceiling we cannot see. Too low costs picture quality; too high costs the picture.
            return {60, 0, 0, 0, 4096, 2304, false, false, false, "generic", 0};
    }
    return {};
}

// A hint above the panel rate is a table error, not a capability: it would turn the PC's fovea
// solver off for a device that can never reach that rate. Clamps instead of asserting, because
// this runs on the connect path of a shipping headset.
inline int ClampFpsHint(int hint, int panelMaxFps) {
    if (hint <= 0) return 0;
    if (panelMaxFps > 0 && hint > panelMaxFps) return panelMaxFps;
    return hint;
}

// Layer 3 safety veto (pure, unit-tested by rincast-headset-tests):
//   codecOk = probe && !deny
//   if (av110 && !av1) av1 = true   (only after denyAv1 veto)
//   dim = min(probe, ceiling); <= 0 falls back to fallbackWidth/fallbackHeight
inline void ApplyDeviceDecodeVeto(const DeviceDecodeProfile& prof, bool& h264, bool& hevc, bool& hevc10,
                                  bool& av1, bool& av110, int& maxWidth, int& maxHeight) {
    (void)h264;
    (void)hevc;
    if (prof.denyHevc10) hevc10 = false;
    if (prof.denyAv1) {
        av1 = false;
        av110 = false;
    }
    if (av110 && !av1) av1 = true;  // a 10-bit AV1 block decodes 8-bit AV1 too
    if (prof.ceilingWidth > 0) maxWidth = std::min(maxWidth, prof.ceilingWidth);
    if (prof.ceilingHeight > 0) maxHeight = std::min(maxHeight, prof.ceilingHeight);
    if (maxWidth <= 0 || maxHeight <= 0) {
        maxWidth = prof.fallbackWidth;
        maxHeight = prof.fallbackHeight;
    }
}

// Infer the Android decoder stack string for Hello optional extension.
// sdk == 0 means "unknown/absent" and MUST NOT be classified as <= 29.
inline const char* InferAndroidDecoderStack(int sdk, bool sawOmxComponent) {
    if (sawOmxComponent || (sdk > 0 && sdk <= 29)) return "legacy-omx";
    if (sdk >= 30) return "codec2";
    return "unknown";
}

}  // namespace rv
