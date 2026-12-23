#pragma once
// NDK entry points introduced in API 28, wrapped for the neo2 flavor (API 27).
//
// A direct call to an API 28 symbol leaves an undefined dynamic reference in
// librincast.so: on Android 8.1 the loader rejects the whole library before
// main() with "symbol not found". Compile-time guards alone are not enough, so
// below API 28 these wrappers resolve the symbol with dlsym at runtime and
// degrade to a safe no-op when it is absent. The standard/quest1 builds (API
// 29) take the direct-call path and are byte-for-byte unchanged.
//
// dlsym/libc: on API 21+ libdl is folded into libc, no extra link flag needed.
//
// Audit for the quest1 flavor (built with -DANDROID_PLATFORM=android-29, minSdk 29), round 32:
// every NDK entry point this app calls needs API 26 or 28, never 29 or later.
//   API 24/26: AMediaCodec_*, AMediaFormat_* (incl. setBuffer), AImageReader_newWithUsage,
//              AImage_getHardwareBuffer/getCropRect/getTimestamp, AHardwareBuffer_describe
//   API 28:    AMediaCodec_getName/releaseName, AAudioStreamBuilder_setUsage/setContentType/
//              setInputPreset, AMEDIAFORMAT_KEY_PRIORITY/OPERATING_RATE (wrapped below)
// Post-28 codec tuning uses string literals ("low-latency", "color-standard", "vendor.qti-*") and
// the QTI component names are gated on the effective API level resolved from three sources below
// (LegacyMediaStackLikely, review C-13), so there is no
// hard API-29 symbol dependency. The quest1 flavor's API-29 dependency is the manifest minimum
// itself: below API 29 the package manager refuses the install (INSTALL_FAILED_OLDER_SDK) before
// any of this runs. Dropping that minimum is not only a gradle change: with
// -DANDROID_PLATFORM=android-25 the wrappers below start dlsym-ing on their own
// (RC_NDK_API_BELOW_28), but the API 26 group then becomes an undefined dynamic reference too, so
// AImageReader_newWithUsage / AImage_getHardwareBuffer / AImage_getCropRect / AImage_getTimestamp /
// AHardwareBuffer_describe would need the same treatment. Until a Quest 1 answers
// `adb shell getprop ro.build.version.sdk` and `ro.product.cpu.abilist`, minSdk stays at 29.

// ---------------------------------------------------------------------------
// Round 32 (review C-13): "which API level may this codec decision trust?".
//
// Pure and property-free on purpose - the caller hands in the strings it read, so the offline harness
// (tools/headset-tests) can drive every branch without a device. The bug this replaces was a single
// source: `ro.build.version.sdk` is empty on Magisk and on some PUI builds, atoi("")==0, and the old
// test `if (sdk > 0 && sdk < 29) return nullptr;` therefore read an unknown device as modern and
// handed Codec2 component names to an Android 8.1 decoder, where create-by-name can only fail.
//
// Rule: oldest source wins. Any source that says "legacy" selects the legacy branch; an absent
// property is not evidence of a modern device.
// ---------------------------------------------------------------------------
#include <cstdlib>
#include <cstring>

namespace rc::android_compat {

// An Android system property that is not set reads back as "". 0 means "unknown" - it is never a
// plausible API level, so callers can tell absence apart from a value.
inline int ParseApiLevel(const char* sdkProp) {
    if (!sdkProp || !*sdkProp) return 0;
    const int value = std::atoi(sdkProp);
    return value > 0 ? value : 0;
}

// True only when the ABI list positively names a 32-bit ABI and no arm64-v8a (the pico-legacy flavor
// is built for exactly that: abiFilters "armeabi-v7a", android-27). Unknown/empty is not evidence.
inline bool AbiList32BitOnly(const char* abilistProp) {
    if (!abilistProp || !*abilistProp) return false;
    if (std::strstr(abilistProp, "arm64-v8a") || std::strstr(abilistProp, "x86_64")) return false;
    return std::strstr(abilistProp, "armeabi") != nullptr || std::strstr(abilistProp, "x86") != nullptr;
}

// ndkApi is __ANDROID_API__ (the flavor's compile-time floor: 27 on pico-legacy, 29 elsewhere).
inline bool LegacyMediaStackLikely(const char* sdkProp, const char* abilistProp, int ndkApi, int minApi) {
    const int sdk = ParseApiLevel(sdkProp);
    if (sdk && sdk < minApi) return true;
    if (AbiList32BitOnly(abilistProp)) return true;
    if (ndkApi > 0 && ndkApi < minApi) return true;
    return false;
}

}  // namespace rc::android_compat

#ifdef __ANDROID__

#include <dlfcn.h>
#include <aaudio/AAudio.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#if defined(__ANDROID_API__) && __ANDROID_API__ < 28
#define RC_NDK_API_BELOW_28 1
#else
#define RC_NDK_API_BELOW_28 0
#endif

namespace rc::android_compat {

// Resolve once, thread-safely, and cache (a missing symbol will not appear later).
template <typename Fn>
inline Fn Resolve(const char* name) {
    return reinterpret_cast<Fn>(dlsym(RTLD_DEFAULT, name));
}

inline media_status_t MediaCodecGetName(AMediaCodec* codec, char** outName) {
#if RC_NDK_API_BELOW_28
    using Fn = media_status_t (*)(AMediaCodec*, char**);
    static const Fn fn = Resolve<Fn>("AMediaCodec_getName");
    if (!fn) {
        *outName = nullptr;
        return AMEDIA_ERROR_UNSUPPORTED;
    }
    return fn(codec, outName);
#else
    return AMediaCodec_getName(codec, outName);
#endif
}

inline void MediaCodecReleaseName(AMediaCodec* codec, char* name) {
#if RC_NDK_API_BELOW_28
    using Fn = void (*)(AMediaCodec*, char*);
    static const Fn fn = Resolve<Fn>("AMediaCodec_releaseName");
    if (!fn) return;
    fn(codec, name);
#else
    AMediaCodec_releaseName(codec, name);
#endif
}

inline void AudioSetUsage(AAudioStreamBuilder* builder, aaudio_usage_t usage) {
#if RC_NDK_API_BELOW_28
    using Fn = void (*)(AAudioStreamBuilder*, aaudio_usage_t);
    static const Fn fn = Resolve<Fn>("AAudioStreamBuilder_setUsage");
    if (!fn) return;
    fn(builder, usage);
#else
    AAudioStreamBuilder_setUsage(builder, usage);
#endif
}

inline void AudioSetContentType(AAudioStreamBuilder* builder, aaudio_content_type_t type) {
#if RC_NDK_API_BELOW_28
    using Fn = void (*)(AAudioStreamBuilder*, aaudio_content_type_t);
    static const Fn fn = Resolve<Fn>("AAudioStreamBuilder_setContentType");
    if (!fn) return;
    fn(builder, type);
#else
    AAudioStreamBuilder_setContentType(builder, type);
#endif
}

inline void AudioSetInputPreset(AAudioStreamBuilder* builder, aaudio_input_preset_t preset) {
#if RC_NDK_API_BELOW_28
    using Fn = void (*)(AAudioStreamBuilder*, aaudio_input_preset_t);
    static const Fn fn = Resolve<Fn>("AAudioStreamBuilder_setInputPreset");
    if (!fn) return;
    fn(builder, preset);
#else
    AAudioStreamBuilder_setInputPreset(builder, preset);
#endif
}

inline aaudio_input_preset_t AudioGetInputPreset(AAudioStream* stream) {
    if (!stream) return static_cast<aaudio_input_preset_t>(AAUDIO_UNSPECIFIED);
#if RC_NDK_API_BELOW_28
    using Fn = aaudio_input_preset_t (*)(AAudioStream*);
    static const Fn fn = Resolve<Fn>("AAudioStream_getInputPreset");
    if (!fn) return static_cast<aaudio_input_preset_t>(AAUDIO_UNSPECIFIED);
    return fn(stream);
#else
    return AAudioStream_getInputPreset(stream);
#endif
}

// AMediaFormat keys that are only declared from API 28. Their values are
// fixed AOSP strings, so a literal is the exact same key on API 27.
inline const char* MediaFormatKeyPriority() {
#if RC_NDK_API_BELOW_28
    return "priority";
#else
    return AMEDIAFORMAT_KEY_PRIORITY;
#endif
}

inline const char* MediaFormatKeyOperatingRate() {
#if RC_NDK_API_BELOW_28
    return "operating-rate";
#else
    return AMEDIAFORMAT_KEY_OPERATING_RATE;
#endif
}

}  // namespace rc::android_compat

#endif  // __ANDROID__
