#include "xr_loader.h"

#include <algorithm>
#include <atomic>
#include <dlfcn.h>
#include <mutex>
#include <vector>
#ifdef __ANDROID__
#include <sys/system_properties.h>
#else
#include <cstdlib>
#endif

#include <cstring>
#include <string>

#include "rc/platform.h"

#define RV_XR_DEFINE(name) PFN_##name name = nullptr;
RV_XR_DEFINE(xrGetInstanceProcAddr)
RV_XR_GLOBAL_FUNCTIONS(RV_XR_DEFINE)
RV_XR_INSTANCE_FUNCTIONS(RV_XR_DEFINE)
#undef RV_XR_DEFINE

namespace rv::xrloader {

namespace {

// Packaged in the APK (see CMakeLists.txt).
constexpr const char* kKhronos = "libopenxr_loader.so";
constexpr const char* kPico = "libopenxr_loader_pico.so";
constexpr const char* kQuest1 = "libopenxr_loader_quest1.so";  // only in the Quest 1 build
constexpr const char* kAndroidXr = "libopenxr.google.so";
std::recursive_mutex g_loaderMutex;
std::atomic<const char*> g_name{kKhronos};
void* g_lib = nullptr;

#ifdef __ANDROID__
std::string Property(const char* name) {
    char value[PROP_VALUE_MAX] = {};
    __system_property_get(name, value);
    value[sizeof(value) - 1] = '\0';
    return value;
}
#else
std::string Property(const char*) { return {}; }  // not a PICO or a Quest 1
#endif

template <typename T>
bool Get(XrInstance instance, const char* name, T& out) {
    if (!xrGetInstanceProcAddr) {
        RC_LOGE("OpenXR: %s not found in %s", name, g_name.load(std::memory_order_acquire));
        return false;
    }
    PFN_xrVoidFunction f = nullptr;
    if (XR_FAILED(xrGetInstanceProcAddr(instance, name, &f)) || !f) {
        RC_LOGE("OpenXR: %s not found in %s", name, g_name.load(std::memory_order_acquire));
        return false;
    }
    out = reinterpret_cast<T>(f);
    return true;
}

[[maybe_unused]] bool IsPicoDevice() {
    const std::string manufacturer = Property("ro.product.manufacturer");
    const std::string brand = Property("ro.product.brand");
    return (strcasecmp(manufacturer.c_str(), "pico") == 0 ||
            strcasecmp(manufacturer.c_str(), "bytedance") == 0 ||
            strcasecmp(brand.c_str(), "pico") == 0 ||
            strcasecmp(brand.c_str(), "bytedance") == 0);
}

// PICO's loader on PICO headsets older than the PICO 4 Ultra.
[[maybe_unused]] bool UsePicoLoader() {
    // The headsets that shipped before PICO OS 5.9 brought the standard loader (as in ALVR).
    // PICO's own loader still works on them after updates, so these always get it; the PICO 4
    // Ultra and anything newer use the standard one. Chinese domestic units report codenames
    // instead of marketing names: the PICO 4 is "Phoenix" (model A8110).
    if (!IsPicoDevice()) return false;
    const std::string manufacturer = Property("ro.product.manufacturer");
    const std::string brand = Property("ro.product.brand");
    const std::string model = Property("ro.product.model");
    const std::string product = Property("ro.product.name");
    RC_LOGI("PICO headset: manufacturer '%s', brand '%s', model '%s', product '%s'",
            manufacturer.c_str(), brand.c_str(), model.c_str(), product.c_str());
    auto eq = [](const std::string& a, const char* b) { return strcasecmp(a.c_str(), b) == 0; };
    if (eq(model, "PICO 4 Ultra") || eq(product, "PICO 4 Ultra") || eq(model, "A9210") || eq(product, "A9210"))
        return false;
    if (eq(model, "Pico Neo 3") || eq(model, "Pico Neo3") || eq(model, "Pico Neo3 Link") || eq(model, "A7H10"))
        return true;
    if (eq(model, "A8110") || eq(model, "A8110 Pro") || eq(model, "PICO 4") || eq(model, "PICO 4 Pro") ||
        eq(model, "PICO 4 Enterprise") || eq(model, "PICO G3"))
        return true;
    return eq(product, "PICO 4") || eq(product, "PICO 4 Pro") || eq(product, "PICO 4 Enterprise") ||
           eq(product, "PICO G3") || eq(product, "Phoenix") || eq(product, "Phoenix Pro");
}

// Meta's loader on the Quest 1, whose Horizon OS stopped before the standard loader worked there.
[[maybe_unused]] bool IsQuest1() {
    return strcasecmp(Property("ro.product.manufacturer").c_str(), "oculus") == 0 &&
           Property("ro.product.device") == "monterey";
}

std::vector<std::string> BuildCandidates() {
    std::vector<std::string> candidates;
    auto addUnique = [&](std::string path) {
        if (path.empty()) return;
        if (std::find(candidates.begin(), candidates.end(), path) == candidates.end()) {
            candidates.push_back(std::move(path));
        }
    };
#ifndef __ANDROID__
    if (const char* env = std::getenv("RINCAST_OPENXR_LOADER"); env && *env) addUnique(env);
    addUnique("libopenxr_loader.so.1");
    addUnique("libopenxr_loader.so");
    const char* homeEnv = std::getenv("HOME");
    const std::string home = (homeEnv && *homeEnv) ? homeEnv : "";
    for (const char* arch : {"linuxarm64", "linux64"}) {
        addUnique(std::string("/opt/steamvr/bin/") + arch + "/libopenxr_loader.so");
        if (!home.empty()) {
            for (const char* steam : {"/.local/share/Steam", "/.steam/steam"})
                addUnique(home + steam + "/steamapps/common/SteamVR/bin/" + arch + "/libopenxr_loader.so");
        }
    }
#else
    if (IsQuest1()) {
        addUnique(kQuest1);
        addUnique(kKhronos);
        addUnique("/system/lib64/libopenxr_loader.so");
        addUnique("/vendor/lib64/libopenxr_loader.so");
    } else if (UsePicoLoader()) {
        addUnique(kPico);
        addUnique(kKhronos);
        addUnique(kAndroidXr);
        addUnique("/system/lib64/libopenxr_loader.so");
        addUnique("/vendor/lib64/libopenxr_loader.so");
        addUnique("/system/lib64/libopenxr.google.so");
        addUnique("/vendor/lib64/libopenxr.google.so");
    } else {
        addUnique(kKhronos);
        if (IsPicoDevice()) addUnique(kPico);
        addUnique(kAndroidXr);
        addUnique("/system/lib64/libopenxr_loader.so");
        addUnique("/vendor/lib64/libopenxr_loader.so");
        addUnique("/system/lib64/libopenxr.google.so");
        addUnique("/vendor/lib64/libopenxr.google.so");
    }
#endif
    return candidates;
}

const std::vector<std::string>& GetCandidates() {
    static const std::vector<std::string> s_candidates = BuildCandidates();
    return s_candidates;
}

void ClearInstanceFunctionsLocked() {
#define RV_XR_CLEAR_INST(name) name = nullptr;
    RV_XR_INSTANCE_FUNCTIONS(RV_XR_CLEAR_INST)
#undef RV_XR_CLEAR_INST
}

}  // namespace

void Unload() {
    std::lock_guard<std::recursive_mutex> lock(g_loaderMutex);
    if (g_lib) {
        dlclose(g_lib);
        g_lib = nullptr;
    }
    xrGetInstanceProcAddr = nullptr;
#define RV_XR_CLEAR(name) name = nullptr;
    RV_XR_GLOBAL_FUNCTIONS(RV_XR_CLEAR)
    RV_XR_INSTANCE_FUNCTIONS(RV_XR_CLEAR)
#undef RV_XR_CLEAR
    g_name.store(kKhronos, std::memory_order_release);
}

size_t CandidateCount() {
    return GetCandidates().size();
}

bool LoadCandidate(size_t index) {
    std::lock_guard<std::recursive_mutex> lock(g_loaderMutex);
    Unload();
    const auto& candidates = GetCandidates();
    if (index >= candidates.size()) return false;
    const std::string& target = candidates[index];
    dlerror();
    g_lib = dlopen(target.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!g_lib) {
        const char* err = dlerror();
        RC_LOGW("OpenXR candidate [%zu/%zu] %s dlopen failed: %s",
                index + 1, candidates.size(), target.c_str(), err ? err : "unknown");
        return false;
    }
    dlerror();
    xrGetInstanceProcAddr = reinterpret_cast<PFN_xrGetInstanceProcAddr>(dlsym(g_lib, "xrGetInstanceProcAddr"));
    if (!xrGetInstanceProcAddr) {
        RC_LOGW("OpenXR: %s has no xrGetInstanceProcAddr", target.c_str());
        Unload();
        return false;
    }
    g_name.store(target.c_str(), std::memory_order_release);
    Dl_info dlInfo{};
    const char* resolvedPath =
        (dladdr(reinterpret_cast<void*>(xrGetInstanceProcAddr), &dlInfo) && dlInfo.dli_fname && *dlInfo.dli_fname)
            ? dlInfo.dli_fname
            : target.c_str();
    RC_LOGI("OpenXR loader loaded: %s (path=%s, candidate %zu/%zu)", target.c_str(), resolvedPath, index + 1,
            candidates.size());
    bool ok = true;
#define RV_XR_GET(name) ok = Get(XR_NULL_HANDLE, #name, name) && ok;
    RV_XR_GLOBAL_FUNCTIONS(RV_XR_GET)
#undef RV_XR_GET
    if (!ok) {
        RC_LOGW("OpenXR candidate %s missing required global functions", target.c_str());
        Unload();
        return false;
    }
    return true;
}

bool Load() {
    std::lock_guard<std::recursive_mutex> lock(g_loaderMutex);
    if (g_lib && xrGetInstanceProcAddr) return true;
    const size_t count = CandidateCount();
    for (size_t i = 0; i < count; i++) {
        if (LoadCandidate(i)) return true;
    }
    RC_LOGE("OpenXR: all loader candidates failed to load");
    return false;
}

bool LoadInstance(XrInstance instance) {
    std::lock_guard<std::recursive_mutex> lock(g_loaderMutex);
    if (instance == XR_NULL_HANDLE || !xrGetInstanceProcAddr) return false;
    bool ok = true;
#undef RV_XR_GET
#define RV_XR_GET(name) ok = Get(instance, #name, name) && ok;
    RV_XR_INSTANCE_FUNCTIONS(RV_XR_GET)
#undef RV_XR_GET
    if (!ok) {
        ClearInstanceFunctionsLocked();
        return false;
    }
    return true;
}

const char* Name() { return g_name.load(std::memory_order_acquire); }

}  // namespace rv::xrloader

