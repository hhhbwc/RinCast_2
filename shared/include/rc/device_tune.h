#pragma once

// Device tune cascade (2026-12-26, r15): picture / decoder tuning per headset MODEL that
// falls back level by level -
//
//     exact model  ->  SoC family  ->  reported caps  ->  generic (the behaviour before
//                                                        this header existed)
//
// A field is resolved on its own: a level only overrides what it has evidence for and
// inherits everything else from the level under it. A measured model row therefore never
// restates what its silicon already says, and an unlisted headset resolves to all-zero =
// exactly what it did before.
//
// What the PC knows about a headset is its hello: Build.MODEL plus the decoder caps the
// headset's own table decided (media/device_caps_logic.h; of that table only the fps hint
// reaches the PC today). The model strings and their order mirror the headset's
// RecognizeVrDevice table (special -> general, so "PICO 4 Ultra" is never read as
// "PICO 4" and "Quest 3S" never as "Quest 3"); TestDeviceTuneCascade pins every name
// VrDeviceName() can produce, so the two tables cannot drift apart silently.
//
// Pure functions, no IO, no clock: the core tests drive the exact matcher the session runs.

#include <algorithm>
#include <cstdint>
#include <string_view>

namespace rc {

enum class SocFamily : uint8_t {
    Unknown = 0,
    LegacyOmx,
    Xr2Gen1,
    Xr2Gen2,
    Xr2PlusGen2,
    FlagshipXr3nm,
    SteamOsArmLinux,
};

enum class DecoderStack : uint8_t { Unknown = 0, LegacyOmx, Codec2, V4l2 };

inline const char* DecoderStackName(DecoderStack stack) {
    switch (stack) {
        case DecoderStack::LegacyOmx: return "legacy-omx";
        case DecoderStack::Codec2: return "codec2";
        case DecoderStack::V4l2: return "v4l2";
        case DecoderStack::Unknown: break;
    }
    return "unknown";
}

inline DecoderStack ParseDecoderStack(std::string_view text) {
    if (text == "legacy-omx") return DecoderStack::LegacyOmx;
    if (text == "codec2") return DecoderStack::Codec2;
    if (text == "v4l2") return DecoderStack::V4l2;
    return DecoderStack::Unknown;
}

// How deep the headset's identity was resolved (for the capability log line).
enum class DeviceTuneLevel : uint8_t { Generic = 0, Caps, Model };

// The hello, reduced to what the cascade reads. Everything is optional; trailing fields carry
// defaults so aggregate initialization {model, hevc10, av1, maxFpsAtMaxRes} stays valid.
struct DeviceIdentity {
    std::string_view model;       // Build.MODEL ("A8110", "Quest 3", "PICO Neo 3", ...); may be empty
    bool hevc10 = false;          // decoder caps from the same hello
    bool av1 = false;
    uint32_t maxFpsAtMaxRes = 0;  // decode-fps hint at max size, 0 = not reported
    uint32_t panelW = 0;          // optional Hello extension: per-eye physical panel width, 0 = unknown
    uint32_t panelH = 0;          // optional Hello extension: per-eye physical panel height, 0 = unknown
    int32_t androidSdk = 0;       // optional Hello extension: ro.build.version.sdk, 0 = unknown
    DecoderStack decoderStack = DecoderStack::Unknown;  // optional Hello extension
};

struct DeviceTune {
    const char* name = "generic";  // the matched model, else the SoC family, else "generic"
    DeviceTuneLevel level = DeviceTuneLevel::Generic;
    SocFamily soc = SocFamily::Unknown;
    // Lowest QP floor the AUTO servo may try below the rung default (stream_governor.h,
    // Loop A). 0 = the servo's own kMinFloor.
    uint32_t qpFloorMin = 0;
    // Bits one frame may carry (KB) before this headset's decode leaves its per-frame
    // budget. 0 = no cap. The encoder's rate plan applies it as
    //     maxBitrate <= maxFrameKb * 8 * rungFps,
    // so it does nothing while every frame's share of the ceiling already fits, and only
    // tightens when the frame-rate rung drops (the fill ladder / the AUTO rate gate) and
    // that share grows. The user's ceiling, the wire accounting and the queue guard keep
    // reading the user's number; only the encoder's per-frame spending is bounded.
    uint32_t maxFrameKb = 0;
    // Which level the frame cap came from: "model" (measured on this model), "soc"
    // (inherited from the silicon family), "none".
    const char* frameCapFrom = "none";
};

namespace detail {

constexpr size_t kDeviceModelMax = 80;  // the hello clamps model to 64 chars

inline void LowerAscii(char (&out)[kDeviceModelMax], std::string_view s) {
    const size_t n = std::min(s.size(), kDeviceModelMax - 1);
    for (size_t i = 0; i < n; ++i) {
        const char c = s[i];
        out[i] = (c >= 'A' && c <= 'Z') ? char(c - 'A' + 'a') : c;
    }
    out[n] = '\0';
}
// `m` is the NUL-terminated lowercased model text.
inline bool Has(const char (&m)[kDeviceModelMax], std::string_view needle) {
    return !needle.empty() && std::string_view(m).find(needle) != std::string_view::npos;
}
inline bool Is(const char (&m)[kDeviceModelMax], std::string_view exact) { return std::string_view(m) == exact; }

struct ModelRow {
    const char* name;
    SocFamily soc;
    uint32_t maxFrameKb;  // 0 = inherit the SoC family's value
    uint32_t qpFloorMin;  // 0 = servo default (kMinFloor)
    bool (*match)(const char (&)[kDeviceModelMax]);
};

// Ordered special -> general, exactly like RecognizeVrDevice. Build.MODEL is all the PC
// gets, so only the needles that can appear in it are listed here (the headset also
// matches ro.product.device / .name, which the hello does not carry).
inline constexpr ModelRow kModelRows[] = {
    {"PICO 4 Ultra", SocFamily::Xr2Gen2, 0, 0, [](const char (&m)[kDeviceModelMax]) {
         return Has(m, "pico 4 ultra") || Has(m, "pico4ultra") || Has(m, "pico ultra") || Has(m, "picoultra") ||
                Has(m, "a9210") || Has(m, "a9211");
     }},
    {"PICO Neo 2", SocFamily::LegacyOmx, 0, 0, [](const char (&m)[kDeviceModelMax]) {
         return Has(m, "neo 2") || Has(m, "neo2") || Has(m, "a7b10");
     }},
    {"PICO Neo 3", SocFamily::Xr2Gen1, 0, 0, [](const char (&m)[kDeviceModelMax]) {
         return Has(m, "neo 3") || Has(m, "neo3") || Has(m, "a7h10") || Has(m, "a6120") || Has(m, "a6150");
     }},
    // Special -> general lock: Ultra -> Enterprise -> Pro -> plain PICO 4.
    // Enterprise is unmeasured (confidence 0) so maxFrameKb/qpFloorMin stay 0.
    {"PICO 4 Enterprise", SocFamily::Xr2Gen1, 0, 0, [](const char (&m)[kDeviceModelMax]) {
         return Has(m, "pico 4 enterprise") || Has(m, "pico4 enterprise") || Has(m, "a8110-e");
     }},
    {"PICO 4 Pro", SocFamily::Xr2Gen1, 0, 0, [](const char (&m)[kDeviceModelMax]) {
         return Has(m, "pico 4 pro") || Has(m, "pico4 pro") || Has(m, "a8110 pro") || Has(m, "a8120");
     }},
    // MEASURED (2026-12-25/26 device logs, HEVC Main10 3520x1760, OMX.qcom decoder): decode
    // time grows with the bits a frame carries (~0.0299 ms/KB + 3.61 ms, r=0.977), so the
    // 16 ms budget at 72 Hz is spent near 416-440 KB -> maxFrameKb=400. On 2026-12-26 r16,
    // letting a still menu (fill 0.02-0.06) step QP floor down to 4 primed 715-862 KB burst
    // frames (loss 2.3%, queue 37 ms) when motion resumed -> qpFloorMin=8.
    {"PICO 4", SocFamily::Xr2Gen1, 400, 8, [](const char (&m)[kDeviceModelMax]) {
         return Has(m, "pico 4") || Has(m, "pico4") || Has(m, "a8110");
     }},
    {"Quest 3S", SocFamily::Xr2Gen2, 0, 0, [](const char (&m)[kDeviceModelMax]) {
         return Has(m, "panther") || Has(m, "quest 3s") || Has(m, "quest3s");
     }},
    {"Quest 3", SocFamily::Xr2Gen2, 0, 0, [](const char (&m)[kDeviceModelMax]) {
         return Has(m, "eureka") || Has(m, "quest 3") || Has(m, "quest3");
     }},
    {"Quest Pro", SocFamily::Xr2Gen1, 0, 0, [](const char (&m)[kDeviceModelMax]) {
         return Has(m, "seacliff") || Has(m, "seabiscuit") || Has(m, "quest pro");
     }},
    {"Quest 2", SocFamily::Xr2Gen1, 0, 0, [](const char (&m)[kDeviceModelMax]) {
         return Has(m, "hollywood") || Has(m, "quest 2") || Has(m, "quest2") || Has(m, "oculus quest 2");
     }},
    {"Quest 1", SocFamily::LegacyOmx, 0, 0, [](const char (&m)[kDeviceModelMax]) {
         return Has(m, "monterey") || Is(m, "quest") || Is(m, "oculus quest");
     }},
    {"Vive Focus 3", SocFamily::Xr2Gen1, 0, 0, [](const char (&m)[kDeviceModelMax]) {
         return Has(m, "focus 3") || Has(m, "focus3") || Is(m, "hf7");
     }},
};

}  // namespace detail

inline const char* SocName(SocFamily soc) {
    switch (soc) {
        case SocFamily::LegacyOmx: return "legacy-omx";
        case SocFamily::Xr2Gen1: return "xr2gen1";
        case SocFamily::Xr2Gen2: return "xr2gen2";
        case SocFamily::Xr2PlusGen2: return "xr2plusgen2";
        case SocFamily::FlagshipXr3nm: return "flagship-xr3nm";
        case SocFamily::SteamOsArmLinux: return "steamos-arm-linux";
        case SocFamily::Unknown: break;
    }
    return "unknown";
}

// Level 3 - the SoC family. Values here need to hold for every part in the family.
inline uint32_t SocMaxFrameKb(SocFamily soc) {
    switch (soc) {
        case SocFamily::Xr2Gen1:
            // Uncapped at family level (r16): the 2026-12-25 PICO 4 5 s-window fit
            // (decode = 0.0299 ms/KB + 3.61 ms, r = 0.977) puts the nominal budget near
            // 416-440 KB at 72 Hz (PICO 4 measured row above keeps 400 KB), but only
            // ~307 KB at 90 Hz and ~200 KB at 120 Hz where Quest 2 often runs. No other
            // XR2 Gen 1 part has been measured yet, so a 450 KB family cap had no basis.
            return 0;
        case SocFamily::LegacyOmx:
        case SocFamily::Xr2Gen2:
        case SocFamily::Xr2PlusGen2:
        case SocFamily::FlagshipXr3nm:
        case SocFamily::SteamOsArmLinux:
        case SocFamily::Unknown:
            break;
    }
    return 0;
}

// Level 2 - what the caps alone say, used only when the model is not one we know: no
// Gen-1 part has an AV1 decoder, and the OMX-generation parts do not decode 10-bit.
// androidSdk == 0 means "unknown/absent" (e.g. old APK) and MUST NOT match <= 29.
inline SocFamily InferSocFamily(const DeviceIdentity& id) {
    if (id.decoderStack == DecoderStack::V4l2) return SocFamily::SteamOsArmLinux;
    if (id.av1) return id.panelW >= 3200u ? SocFamily::Xr2PlusGen2 : SocFamily::Xr2Gen2;
    if (id.hevc10) return SocFamily::Xr2Gen1;
    if (id.decoderStack == DecoderStack::LegacyOmx || (id.androidSdk > 0 && id.androidSdk <= 29))
        return SocFamily::LegacyOmx;
    return SocFamily::Unknown;
}

inline DeviceTune ResolveDeviceTune(const DeviceIdentity& id) {
    DeviceTune t{};
    char m[detail::kDeviceModelMax];
    detail::LowerAscii(m, id.model);
    const detail::ModelRow* row = nullptr;
    for (const auto& r : detail::kModelRows) {
        if (r.match(m)) {
            row = &r;
            break;
        }
    }
    if (row) {
        // Level 4 (Layer 3 safety veto): the exact model knows its own silicon and may carry
        // measured numbers; a false id.av1 from an old Hello never overrides row->soc.
        t.name = row->name;
        t.level = DeviceTuneLevel::Model;
        t.soc = row->soc;
        if (row->maxFrameKb) {
            t.maxFrameKb = row->maxFrameKb;
            t.frameCapFrom = "model";
        }
        if (row->qpFloorMin) t.qpFloorMin = row->qpFloorMin;
    } else {
        t.soc = InferSocFamily(id);
        if (t.soc != SocFamily::Unknown) {
            t.level = DeviceTuneLevel::Caps;
            t.name = SocName(t.soc);
        }
    }
    // An unset field falls through to the next level down.
    if (!t.maxFrameKb) {
        t.maxFrameKb = SocMaxFrameKb(t.soc);
        if (t.maxFrameKb) t.frameCapFrom = "soc";
    }
    // Levels 2 and 1 set nothing yet: what is still 0 here is the pre-cascade behaviour.
    return t;
}

// Phase 2 Track A: full eight-dimensional CapabilityProfile (SoC, decoder stack, panel/optics,
// eye tracking, face/body, hand/controller, MR passthrough, connectivity).
enum class OpticsType : uint8_t { Unknown = 0, Fresnel, Pancake, FourFoldPancake };
enum class ResolutionTier : uint8_t { Pct80 = 0, Pct100, Pct150, Pct100WeakNet80 };

struct CapabilityProfile {
    const char* name = "generic";
    SocFamily soc = SocFamily::Unknown;
    DecoderStack decoderStack = DecoderStack::Unknown;
    OpticsType optics = OpticsType::Unknown;
    uint32_t panelW = 0, panelH = 0, panelMaxFps = 0;
    uint64_t safeEncodePxPerSec = 0;  // 0 = unmeasured ceiling
    uint32_t maxFrameKb = 0;          // non-zero ONLY when confidence == 2
    uint32_t qpFloorMin = 0;          // non-zero ONLY when confidence == 2
    bool denyAv1 = false, denyHevc10 = false, allowMultiSlice = false;
    bool builtinEye = false, builtinFace = false, handAim = true;
    uint8_t confidence = 0;           // 0=fallback/unmeasured, 1=spec, 2=device-measured
    bool preferTenBit = false;        // Dim 3: OLED / Micro-OLED 10-bit preference
    bool colorPassthrough = false;    // Dim 7: color MR passthrough
    uint8_t wifiGen = 0;              // Dim 8: Wi-Fi generation (5/6/7, 0 = unknown)
};

// Layer 3 safety veto: reported AV1 capability never overrides a model/SoC denyAv1 veto.
inline bool AllowAv1ForProfile(const CapabilityProfile& p, bool reportedAv1) {
    return reportedAv1 && !p.denyAv1;
}

inline CapabilityProfile ResolveCapabilityProfile(const DeviceIdentity& id) {
    // Layer 3 safety veto: if id.model matches kModelRows (e.g. Quest 2 / PICO 4 on Xr2Gen1),
    // tune.soc is locked to the model row and is never upgraded by a spurious id.av1 == true.
    const DeviceTune tune = ResolveDeviceTune(id);
    CapabilityProfile p{};
    p.name = tune.name;
    p.soc = tune.soc;
    p.maxFrameKb = tune.maxFrameKb;
    p.qpFloorMin = tune.qpFloorMin;
    const bool reportedLegacyOmx =
        id.decoderStack == DecoderStack::LegacyOmx || (id.androidSdk > 0 && id.androidSdk <= 29);
    const DecoderStack fallbackCodec2 =
        id.decoderStack != DecoderStack::Unknown ? id.decoderStack : DecoderStack::Codec2;
    switch (tune.soc) {
        case SocFamily::LegacyOmx:
            p.decoderStack = DecoderStack::LegacyOmx;
            p.denyAv1 = true;
            p.denyHevc10 = true;
            p.allowMultiSlice = false;
            break;
        case SocFamily::Xr2Gen1:
            p.decoderStack = reportedLegacyOmx ? DecoderStack::LegacyOmx : DecoderStack::Codec2;
            p.denyAv1 = true;
            p.allowMultiSlice = (p.decoderStack != DecoderStack::LegacyOmx && id.maxFpsAtMaxRes == 0);
            break;
        case SocFamily::Xr2Gen2:
            p.decoderStack = fallbackCodec2;
            p.allowMultiSlice = (p.decoderStack != DecoderStack::LegacyOmx && id.maxFpsAtMaxRes == 0);
            break;
        case SocFamily::Xr2PlusGen2:
        case SocFamily::FlagshipXr3nm:
            p.decoderStack = fallbackCodec2;
            p.preferTenBit = true;
            p.allowMultiSlice = (p.decoderStack != DecoderStack::LegacyOmx && id.maxFpsAtMaxRes == 0);
            break;
        case SocFamily::SteamOsArmLinux:
            p.decoderStack = DecoderStack::V4l2;
            p.allowMultiSlice = (id.maxFpsAtMaxRes == 0);
            break;
        case SocFamily::Unknown:
            p.decoderStack = id.decoderStack;
            p.allowMultiSlice = false;
            break;
    }
    const std::string_view n(tune.name);
    if (n == "PICO 4") {
        p.decoderStack = DecoderStack::LegacyOmx;
        p.optics = OpticsType::Pancake;
        p.panelW = 2160; p.panelH = 2160; p.panelMaxFps = 90;
        p.safeEncodePxPerSec = 446'054'400ULL;  // 1760*1760*2*72 measured ceiling
        p.allowMultiSlice = false;
        p.handAim = false;
        p.colorPassthrough = true;
        p.wifiGen = 6;
        p.confidence = 2;
    } else if (n == "PICO 4 Enterprise") {
        p.decoderStack = DecoderStack::LegacyOmx;
        p.optics = OpticsType::Pancake;
        p.panelW = 2160; p.panelH = 2160; p.panelMaxFps = 90;
        p.allowMultiSlice = false;
        p.builtinEye = true; p.builtinFace = true;
        p.colorPassthrough = true;
        p.wifiGen = 6;
        p.confidence = 0;
    } else if (n == "PICO 4 Pro") {
        p.decoderStack = DecoderStack::LegacyOmx;
        p.optics = OpticsType::Pancake;
        p.panelW = 2160; p.panelH = 2160; p.panelMaxFps = 90;
        p.allowMultiSlice = false;
        p.builtinEye = true; p.builtinFace = true;
        p.confidence = 1;
    } else if (n == "PICO 4 Ultra") {
        p.optics = OpticsType::Pancake;
        p.panelW = 2160; p.panelH = 2160; p.panelMaxFps = 90;
        p.confidence = 1;
    } else if (n == "PICO Neo 3") {
        p.optics = OpticsType::Fresnel;
        p.panelW = 1832; p.panelH = 1920; p.panelMaxFps = 120;
        p.confidence = 1;
    } else if (n == "PICO Neo 2") {
        p.optics = OpticsType::Fresnel;
        p.panelW = 1920; p.panelH = 2160; p.panelMaxFps = 75;
        p.confidence = 2;
    } else if (n == "Quest 3") {
        p.optics = OpticsType::Pancake;
        p.panelW = 2064; p.panelH = 2208; p.panelMaxFps = 120;
        p.confidence = 1;
    } else if (n == "Quest 3S") {
        p.optics = OpticsType::Fresnel;
        p.panelW = 1832; p.panelH = 1920; p.panelMaxFps = 120;
        p.confidence = 1;
    } else if (n == "Quest Pro") {
        p.optics = OpticsType::Pancake;
        p.panelW = 1800; p.panelH = 1920; p.panelMaxFps = 90;
        p.builtinEye = true; p.builtinFace = true;
        p.confidence = 1;
    } else if (n == "Quest 2") {
        p.optics = OpticsType::Fresnel;
        p.panelW = 1832; p.panelH = 1920; p.panelMaxFps = 120;
        p.confidence = 1;
    } else if (n == "Quest 1") {
        p.optics = OpticsType::Fresnel;
        p.panelW = 1440; p.panelH = 1600; p.panelMaxFps = 72;
        p.confidence = 1;
    } else if (n == "Vive Focus 3") {
        p.optics = OpticsType::Fresnel;
        p.panelW = 2448; p.panelH = 2448; p.panelMaxFps = 90;
        p.confidence = 1;
    }
    // Cautiously backfill physical panel dimensions from Hello ONLY when the model table
    // does not already carry verified panel dimensions.
    if (p.panelW == 0 && p.panelH == 0 && id.panelW > 0 && id.panelH > 0) {
        p.panelW = id.panelW;
        p.panelH = id.panelH;
    }
    if (p.confidence < 2) {
        p.maxFrameKb = 0;
        p.qpFloorMin = 0;
    }
    return p;
}

}  // namespace rc
