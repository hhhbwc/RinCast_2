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
