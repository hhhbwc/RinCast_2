#include "jni_bridge.h"

#include <android_native_app_glue.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <vector>

#include "rc/platform.h"

namespace rv {

namespace {
JavaVM* g_vm = nullptr;
jobject g_activity = nullptr;
std::string g_deviceId, g_model, g_filesDir;

jstring FromUtf8(JNIEnv* env, const std::string& s) {
    std::vector<jchar> u16;
    u16.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        const uint8_t c0 = static_cast<uint8_t>(s[i]);
        uint32_t cp = 0xFFFD;
        if (c0 < 0x80) {
            cp = c0;
            i += 1;
        } else if ((c0 & 0xE0) == 0xC0) {
            if (i + 1 < s.size() && (static_cast<uint8_t>(s[i + 1]) & 0xC0) == 0x80) {
                const uint32_t v = ((c0 & 0x1Fu) << 6) | (static_cast<uint8_t>(s[i + 1]) & 0x3Fu);
                if (v >= 0x80) {
                    cp = v;
                    i += 2;
                } else {
                    i += 1;
                }
            } else {
                i += 1;
            }
        } else if ((c0 & 0xF0) == 0xE0) {
            if (i + 2 < s.size() && (static_cast<uint8_t>(s[i + 1]) & 0xC0) == 0x80 &&
                (static_cast<uint8_t>(s[i + 2]) & 0xC0) == 0x80) {
                const uint32_t v = ((c0 & 0x0Fu) << 12) | ((static_cast<uint8_t>(s[i + 1]) & 0x3Fu) << 6) |
                                   (static_cast<uint8_t>(s[i + 2]) & 0x3Fu);
                if (v >= 0x800 && !(v >= 0xD800 && v <= 0xDFFF)) {
                    cp = v;
                    i += 3;
                } else {
                    i += 1;
                }
            } else {
                i += 1;
            }
        } else if ((c0 & 0xF8) == 0xF0) {
            if (i + 3 < s.size() && (static_cast<uint8_t>(s[i + 1]) & 0xC0) == 0x80 &&
                (static_cast<uint8_t>(s[i + 2]) & 0xC0) == 0x80 && (static_cast<uint8_t>(s[i + 3]) & 0xC0) == 0x80) {
                const uint32_t v = ((c0 & 0x07u) << 18) | ((static_cast<uint8_t>(s[i + 1]) & 0x3Fu) << 12) |
                                   ((static_cast<uint8_t>(s[i + 2]) & 0x3Fu) << 6) |
                                   (static_cast<uint8_t>(s[i + 3]) & 0x3Fu);
                if (v >= 0x10000 && v <= 0x10FFFF) {
                    cp = v;
                    i += 4;
                } else {
                    i += 1;
                }
            } else {
                i += 1;
            }
        } else {
            i += 1;
        }
        if (cp <= 0xFFFF) {
            u16.push_back(static_cast<jchar>(cp));
        } else {
            cp -= 0x10000;
            u16.push_back(static_cast<jchar>(0xD800u | (cp >> 10)));
            u16.push_back(static_cast<jchar>(0xDC00u | (cp & 0x3FFu)));
        }
    }
    const jchar empty = 0;
    return env->NewString(u16.empty() ? &empty : u16.data(), static_cast<jsize>(u16.size()));
}

std::string ToString(JNIEnv* env, jstring s) {
    if (!s) return {};
    const jsize len = env->GetStringLength(s);
    const jchar* chars = env->GetStringChars(s, nullptr);
    std::string out;
    if (chars && len > 0) {
        out.reserve(static_cast<size_t>(len));
        for (jsize i = 0; i < len;) {
            uint32_t cp = chars[i];
            if (cp >= 0xD800 && cp <= 0xDBFF) {
                if (i + 1 < len && chars[i + 1] >= 0xDC00 && chars[i + 1] <= 0xDFFF) {
                    cp = 0x10000u + (((cp - 0xD800u) << 10) | (static_cast<uint32_t>(chars[i + 1]) - 0xDC00u));
                    i += 2;
                } else {
                    cp = 0xFFFD;
                    i += 1;
                }
            } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
                cp = 0xFFFD;
                i += 1;
            } else {
                i += 1;
            }
            if (cp < 0x80) {
                out.push_back(static_cast<char>(cp));
            } else if (cp < 0x800) {
                out.push_back(static_cast<char>(0xC0u | (cp >> 6)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            } else if (cp < 0x10000) {
                out.push_back(static_cast<char>(0xE0u | (cp >> 12)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            } else {
                out.push_back(static_cast<char>(0xF0u | (cp >> 18)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 12) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | ((cp >> 6) & 0x3Fu)));
                out.push_back(static_cast<char>(0x80u | (cp & 0x3Fu)));
            }
        }
    }
    if (chars) env->ReleaseStringChars(s, chars);
    env->DeleteLocalRef(s);
    return out;
}

std::string CallString(const char* method) {
    JniScope scope;
    JNIEnv* env = scope.env();
    if (!env || !g_activity) return {};
    if (env->ExceptionCheck()) env->ExceptionClear();
    jclass cls = env->GetObjectClass(g_activity);
    if (!cls) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        return {};
    }
    jmethodID m = env->GetMethodID(cls, method, "()Ljava/lang/String;");
    if (!m) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return {};
    }
    jobject res = env->CallObjectMethod(g_activity, m);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return {};
    }
    std::string out = ToString(env, static_cast<jstring>(res));
    env->DeleteLocalRef(cls);
    return out;
}
}  // namespace

JniScope::JniScope() {
    if (g_vm && g_vm->GetEnv(reinterpret_cast<void**>(&m_env), JNI_VERSION_1_6) == JNI_EDETACHED) {
        if (g_vm->AttachCurrentThread(&m_env, nullptr) == JNI_OK) {
            m_attached = true;
        } else {
            m_env = nullptr;
        }
    }
    if (m_env && m_env->ExceptionCheck()) {
        m_env->ExceptionClear();
    }
}

JniScope::~JniScope() {
    if (m_env && m_env->ExceptionCheck()) {
        m_env->ExceptionClear();
    }
    if (m_attached && g_vm) g_vm->DetachCurrentThread();
}

void Platform::Init(android_app* app) {
    g_vm = app->activity->vm;
    g_activity = app->activity->clazz;
    g_deviceId = CallString("getRinCastDeviceId");
    g_model = CallString("getDeviceModel");
    g_filesDir = CallString("getFilesPath");
}

JavaVM* Platform::Vm() { return g_vm; }
jobject Platform::Activity() { return g_activity; }
std::string Platform::DeviceId() { return g_deviceId; }
std::string Platform::DeviceModel() { return g_model; }
std::string Platform::FilesDir() { return g_filesDir; }
std::string Platform::SystemLocale() { return CallString("getSystemLocale"); }

bool Platform::HasMicPermission() {
    JniScope scope;
    JNIEnv* env = scope.env();
    if (!env || !g_activity) return false;
    if (env->ExceptionCheck()) env->ExceptionClear();
    jclass cls = env->GetObjectClass(g_activity);
    if (!cls) return false;
    jmethodID m = env->GetMethodID(cls, "hasMicPermission", "()Z");
    const bool ok = m ? env->CallBooleanMethod(g_activity, m) : false;
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
    return ok;
}

rc::BatteryState Platform::HeadsetBattery() {
    JniScope scope;
    auto* env = scope.env();
    if (!env) return {};
    jclass cls = env->GetObjectClass(g_activity);
    jmethodID method = env->GetMethodID(cls, "getHeadsetBattery", "()I");
    const int value = method ? env->CallIntMethod(g_activity, method) : -1;
    env->DeleteLocalRef(cls);
    if (env->ExceptionCheck()) { env->ExceptionClear(); return {}; }
    if (value < 0 || (value & 255) > 100) return {};
    return {float(value & 255) / 100.f, rc::kBatteryValid |
        ((value & 256) ? rc::kBatteryChargingKnown : 0u) | ((value & 512) ? rc::kBatteryCharging : 0u)};
}

void Platform::SetStreamingLocks(bool enable) {
    JniScope scope;
    JNIEnv* env = scope.env();
    if (!env || !g_activity) return;
    if (env->ExceptionCheck()) env->ExceptionClear();
    jclass cls = env->GetObjectClass(g_activity);
    if (!cls) return;
    jmethodID m = env->GetMethodID(cls, "setStreamingLocks", "(Z)V");
    if (m) env->CallVoidMethod(g_activity, m, jboolean(enable));
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
}

void Platform::PlaySound(Sound sound) {
    JniScope scope;
    JNIEnv* env = scope.env();
    if (!env || !g_activity) return;
    if (env->ExceptionCheck()) env->ExceptionClear();
    jclass cls = env->GetObjectClass(g_activity);
    if (!cls) return;
    jmethodID m = env->GetMethodID(cls, "playUiSound", "(I)V");
    if (m) env->CallVoidMethod(g_activity, m, jint(sound));
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
}

void Platform::RequestPermissions(const std::vector<std::string>& permissions) {
    std::string list;
    for (const auto& p : permissions) list += (list.empty() ? "" : ",") + p;
    if (list.empty()) return;
    JniScope scope;
    JNIEnv* env = scope.env();
    if (!env || !g_activity) return;
    if (env->ExceptionCheck()) env->ExceptionClear();
    jclass cls = env->GetObjectClass(g_activity);
    if (!cls) return;
    jmethodID m = env->GetMethodID(cls, "requestPermissionList", "(Ljava/lang/String;)V");
    // GetMethodID raises NoSuchMethodError on a pending exception. JNI forbids further calls
    // (incl. NewString inside FromUtf8) while an exception is pending; ART aborts on CheckJNI.
    if (!m || env->ExceptionCheck()) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return;
    }
    jstring s = FromUtf8(env, list);
    if (s && !env->ExceptionCheck()) env->CallVoidMethod(g_activity, m, s);
    if (s) env->DeleteLocalRef(s);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
}

void Platform::SetUsbNetwork(bool on) {
    JniScope scope;
    JNIEnv* env = scope.env();
    if (!env || !g_activity) return;
    if (env->ExceptionCheck()) env->ExceptionClear();
    jclass cls = env->GetObjectClass(g_activity);
    if (!cls) return;
    jmethodID m = env->GetMethodID(cls, "setUsbNetwork", "(Z)V");
    if (m) env->CallVoidMethod(g_activity, m, jboolean(on));
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
}

Platform::UsbNetwork Platform::GetUsbNetwork() {
    UsbNetwork u;
    const std::string s = CallString("usbNetworkState");
    unsigned long long handle = 0;
    int state = 0, kbps = 0, used = 0;
    if (std::sscanf(s.c_str(), "%d,%llu,%d,%n", &state, &handle, &kbps, &used) >= 3) {
        u.state = UsbNetwork::State(std::clamp(state, 0, 3));
        u.handle = handle;
        u.kbps = kbps;
        if (used > 0 && size_t(used) <= s.size()) u.interface = s.substr(size_t(used));
    }
    return u;
}

Platform::VideoDecoderCapsResult Platform::VideoDecoderCaps() {
    VideoDecoderCapsResult res;
    JniScope scope;
    JNIEnv* env = scope.env();
    if (!env || !g_activity) return res;
    if (env->ExceptionCheck()) env->ExceptionClear();
    jclass cls = env->GetObjectClass(g_activity);
    if (!cls) return res;
    jmethodID m = env->GetMethodID(cls, "queryVideoDecoderCaps", "()[I");
    if (!m) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return res;
    }
    jintArray arr = static_cast<jintArray>(env->CallObjectMethod(g_activity, m));
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        if (arr) env->DeleteLocalRef(arr);
        env->DeleteLocalRef(cls);
        return res;
    }
    if (arr) {
        jsize len = env->GetArrayLength(arr);
        if (len >= 7) {
            jint buf[7];
            env->GetIntArrayRegion(arr, 0, 7, buf);
            if (!env->ExceptionCheck()) {
                res.valid = true;
                res.h264 = buf[0] != 0;
                res.hevc = buf[1] != 0;
                res.hevc10 = buf[2] != 0;
                res.av1 = buf[3] != 0;
                res.av110 = buf[4] != 0;
                if (buf[5] > 0) res.maxWidth = buf[5];
                if (buf[6] > 0) res.maxHeight = buf[6];
            } else {
                env->ExceptionClear();
            }
        }
        env->DeleteLocalRef(arr);
    }
    env->DeleteLocalRef(cls);
    return res;
}

void Platform::Speak(const std::string& text) {
    JniScope scope;
    JNIEnv* env = scope.env();
    if (!env || !g_activity) return;
    if (env->ExceptionCheck()) env->ExceptionClear();
    jclass cls = env->GetObjectClass(g_activity);
    if (!cls) return;
    jmethodID m = env->GetMethodID(cls, "speak", "(Ljava/lang/String;)V");
    if (!m) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return;
    }
    jstring s = FromUtf8(env, text);
    if (s) {
        env->CallVoidMethod(g_activity, m, s);
        env->DeleteLocalRef(s);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
}

void Platform::OpenUrl(const std::string& url) {
    if (url.compare(0, 8, "https://") != 0) return;
    JniScope scope;
    JNIEnv* env = scope.env();
    if (!env || !g_activity) return;
    if (env->ExceptionCheck()) env->ExceptionClear();
    jclass cls = env->GetObjectClass(g_activity);
    if (!cls) return;
    jmethodID m = env->GetMethodID(cls, "openUrl", "(Ljava/lang/String;)V");
    if (!m) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return;
    }
    jstring s = FromUtf8(env, url);
    if (s) {
        env->CallVoidMethod(g_activity, m, s);
        env->DeleteLocalRef(s);
    }
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
}

bool Platform::ScreenshotStorageOk() {
    JniScope scope;
    JNIEnv* env = scope.env();
    jclass cls = env->GetObjectClass(g_activity);
    jmethodID m = env->GetMethodID(cls, "screenshotStorageOk", "()Z");
    const jboolean ok = env->CallBooleanMethod(g_activity, m);
    env->DeleteLocalRef(cls);
    return ok;
}

void Platform::OpenStorageSettings() {
    JniScope scope;
    JNIEnv* env = scope.env();
    jclass cls = env->GetObjectClass(g_activity);
    jmethodID m = env->GetMethodID(cls, "openStorageSettings", "()V");
    env->CallVoidMethod(g_activity, m);
    env->DeleteLocalRef(cls);
}

HttpResult Platform::Http(const std::string& method, const std::string& url, const std::string& body,
                          const std::string& bearer, int timeoutMs) {
    JniScope scope;
    JNIEnv* env = scope.env();
    if (!env || !g_activity) return {};
    if (env->ExceptionCheck()) env->ExceptionClear();
    jclass cls = env->GetObjectClass(g_activity);
    if (!cls) return {};
    jmethodID m = env->GetMethodID(
        cls, "httpRequest", "(Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;Ljava/lang/String;I)Ljava/lang/String;");
    if (!m) {
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return {};
    }
    // Each NewString (inside FromUtf8) can raise OOM; JNI forbids subsequent calls while an
    // exception is pending. Check between allocations and bail out cleanly before CallObjectMethod.
    jstring jm = FromUtf8(env, method);
    if (!jm || env->ExceptionCheck()) {
        if (jm) env->DeleteLocalRef(jm);
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return {};
    }
    jstring ju = FromUtf8(env, url);
    if (!ju || env->ExceptionCheck()) {
        env->DeleteLocalRef(jm);
        if (ju) env->DeleteLocalRef(ju);
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return {};
    }
    jstring jb = FromUtf8(env, body);
    if (!jb || env->ExceptionCheck()) {
        env->DeleteLocalRef(jm);
        env->DeleteLocalRef(ju);
        if (jb) env->DeleteLocalRef(jb);
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return {};
    }
    jstring jt = FromUtf8(env, bearer);
    if (!jt || env->ExceptionCheck()) {
        env->DeleteLocalRef(jm);
        env->DeleteLocalRef(ju);
        env->DeleteLocalRef(jb);
        if (jt) env->DeleteLocalRef(jt);
        if (env->ExceptionCheck()) env->ExceptionClear();
        env->DeleteLocalRef(cls);
        return {};
    }
    jobject res = env->CallObjectMethod(g_activity, m, jm, ju, jb, jt, timeoutMs);
    if (jm) env->DeleteLocalRef(jm);
    if (ju) env->DeleteLocalRef(ju);
    if (jb) env->DeleteLocalRef(jb);
    if (jt) env->DeleteLocalRef(jt);
    env->DeleteLocalRef(cls);
    if (env->ExceptionCheck()) {
        env->ExceptionClear();
        return {};
    }
    const std::string raw = ToString(env, static_cast<jstring>(res));
    HttpResult r;
    const size_t nl = raw.find('\n');
    r.status = std::atoi(raw.substr(0, nl).c_str());
    r.body = nl == std::string::npos ? "" : raw.substr(nl + 1);
    return r;
}

void Platform::CancelHttp() {
    JniScope scope;
    JNIEnv* env = scope.env();
    if (!env || !g_activity) return;
    if (env->ExceptionCheck()) env->ExceptionClear();
    jclass cls = env->GetObjectClass(g_activity);
    if (!cls) return;
    jmethodID m = env->GetMethodID(cls, "cancelHttpRequests", "()V");
    if (m) env->CallVoidMethod(g_activity, m);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
}

void Platform::ResetHttpCancel() {
    JniScope scope;
    JNIEnv* env = scope.env();
    if (!env || !g_activity) return;
    if (env->ExceptionCheck()) env->ExceptionClear();
    jclass cls = env->GetObjectClass(g_activity);
    if (!cls) return;
    jmethodID m = env->GetMethodID(cls, "resetHttpCancel", "()V");
    if (m) env->CallVoidMethod(g_activity, m);
    if (env->ExceptionCheck()) env->ExceptionClear();
    env->DeleteLocalRef(cls);
}

}  // namespace rv
