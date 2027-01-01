#include "audio.h"

#include "rc/audio_resampler.h"
#include "rc/mic_denoise.h"
#include "mic_volume_policy.h"

#include <audioclient.h>
#include <avrt.h>
#include <endpointvolume.h>
#include <initguid.h>
#include <propkeydef.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmdeviceapi.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <sstream>
#include <vector>

#include "../util.h"
#include "rc/platform.h"
#include "rc/protocol.h"

#pragma comment(lib, "ole32.lib")

namespace rcs {

namespace {

// Undocumented but stable (Windows 7+) interface used by the Sound control
// panel to change default endpoints.
MIDL_INTERFACE("f8679f50-850a-41cf-9c72-430f290290c8")
IPolicyConfig : public IUnknown {
   public:
    virtual HRESULT STDMETHODCALLTYPE GetMixFormat(PCWSTR, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetDeviceFormat(PCWSTR, INT, WAVEFORMATEX**) = 0;
    virtual HRESULT STDMETHODCALLTYPE ResetDeviceFormat(PCWSTR) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDeviceFormat(PCWSTR, WAVEFORMATEX*, WAVEFORMATEX*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetProcessingPeriod(PCWSTR, INT, PINT64, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetProcessingPeriod(PCWSTR, PINT64) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetShareMode(PCWSTR, void*) = 0;
    virtual HRESULT STDMETHODCALLTYPE GetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetPropertyValue(PCWSTR, const PROPERTYKEY&, PROPVARIANT*) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetDefaultEndpoint(PCWSTR deviceId, ERole role) = 0;
    virtual HRESULT STDMETHODCALLTYPE SetEndpointVisibility(PCWSTR, INT) = 0;
};
const CLSID CLSID_PolicyConfigClient = {0x870af99c, 0x171d, 0x4f9e, {0xaf, 0x0d, 0xe6, 0x3d, 0xf4, 0x0c, 0x2b, 0xc9}};

ComPtr<IMMDeviceEnumerator> Enumerator() {
    ComPtr<IMMDeviceEnumerator> e;
    CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&e));
    return e;
}

std::wstring DevicePropertyString(IMMDevice* device, const PROPERTYKEY& key) {
    if (!device) return {};
    ComPtr<IPropertyStore> props;
    std::wstring value;
    if (SUCCEEDED(device->OpenPropertyStore(STGM_READ, &props)) && props) {
        PROPVARIANT v;
        PropVariantInit(&v);
        if (SUCCEEDED(props->GetValue(key, &v)) && v.vt == VT_LPWSTR && v.pwszVal) value = v.pwszVal;
        PropVariantClear(&v);
    }
    return value;
}

std::wstring FriendlyName(IMMDevice* device) { return DevicePropertyString(device, PKEY_Device_FriendlyName); }

std::wstring NormalizeEndpointToken(std::wstring s) {
    auto trim = [](std::wstring& t) {
        size_t a = 0;
        while (a < t.size() && (t[a] == L' ' || t[a] == L'\t')) ++a;
        size_t b = t.size();
        while (b > a && (t[b - 1] == L' ' || t[b - 1] == L'\t')) --b;
        t = t.substr(a, b - a);
    };
    trim(s);
    // Strip Windows numeric disambiguators like "2- Steam Streaming Speakers" or "3- RinCast Speaker".
    size_t i = 0;
    while (i < s.size() && s[i] >= L'0' && s[i] <= L'9') ++i;
    if (i > 0 && i < s.size() && s[i] == L'-') {
        s = s.substr(i + 1);
        trim(s);
    }
    for (wchar_t& ch : s) {
        if (ch >= L'A' && ch <= L'Z') ch = wchar_t(ch - L'A' + L'a');
    }
    return s;
}

bool EndpointMatchesName(const std::wstring& friendlyName, const std::wstring& deviceDesc,
                         const std::wstring& ifaceName, const wchar_t* name) {
    if (!name || !*name) return false;
    const std::wstring want = NormalizeEndpointToken(name);
    if (want.empty()) return false;

    const std::wstring normDesc = NormalizeEndpointToken(deviceDesc);
    if (!normDesc.empty() && normDesc == want) return true;

    const std::wstring normFn = NormalizeEndpointToken(friendlyName);
    if (normFn == want) return true;

    // Extract outer prefix and inner parenthesized token for both ASCII (...) and full-width CJK （...）.
    auto checkParens = [&](wchar_t openCh, wchar_t closeCh) {
        const size_t open = friendlyName.find(openCh);
        if (open == std::wstring::npos) return false;
        if (NormalizeEndpointToken(friendlyName.substr(0, open)) == want) return true;
        const size_t close = friendlyName.rfind(closeCh);
        if (close != std::wstring::npos && close > open + 1) {
            if (NormalizeEndpointToken(friendlyName.substr(open + 1, close - open - 1)) == want) return true;
        }
        return false;
    };
    if (checkParens(L'(', L')') || checkParens(L'\xFF08', L'\xFF09')) return true;

    // Fallback to adapter interface name (e.g. localized "スピーカー (Steam Streaming Speakers)")
    // only when DeviceDesc is not a different named RinCast sub-endpoint (e.g. "... Feed").
    const std::wstring normIface = NormalizeEndpointToken(ifaceName);
    if (!normIface.empty() && normIface == want && normDesc.find(L"feed") == std::wstring::npos) return true;
    return false;
}

bool IsKnownMicFeedEndpoint(IMMDevice* d) {
    if (!d) return false;
    const std::wstring fn = FriendlyName(d);
    const std::wstring desc = DevicePropertyString(d, PKEY_Device_DeviceDesc);
    const std::wstring iface = DevicePropertyString(d, PKEY_DeviceInterface_FriendlyName);
    return EndpointMatchesName(fn, desc, iface, L"RinCast Microphone Feed") ||
           EndpointMatchesName(fn, desc, iface, L"Steam Streaming Microphone");
}

// Endpoint friendly names vary across Windows locales and reinstalls
// (e.g. "スピーカー (2- Steam Streaming Speakers)", "RinCast Speaker (RinCast Virtual Audio)").
ComPtr<IMMDevice> FindEndpoint(EDataFlow flow, const wchar_t* name) {
    auto e = Enumerator();
    if (!e || !name || !*name) return nullptr;
    ComPtr<IMMDeviceCollection> col;
    if (FAILED(e->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, &col)) || !col) return nullptr;
    UINT count = 0;
    if (FAILED(col->GetCount(&count))) return nullptr;
    for (UINT i = 0; i < count; i++) {
        ComPtr<IMMDevice> d;
        if (FAILED(col->Item(i, &d)) || !d) continue;
        const std::wstring fn = FriendlyName(d.Get());
        const std::wstring desc = DevicePropertyString(d.Get(), PKEY_Device_DeviceDesc);
        const std::wstring iface = DevicePropertyString(d.Get(), PKEY_DeviceInterface_FriendlyName);
        if (EndpointMatchesName(fn, desc, iface, name)) return d;
    }
    return nullptr;
}

// Headless/speakerless fallback: prefer eConsole, then eMultimedia, then any active
// non-mic-feed render endpoint so loopback never deadlocks or feeds back the virtual mic.
ComPtr<IMMDevice> FindFallbackRenderEndpoint() {
    auto e = Enumerator();
    if (!e) return nullptr;
    const ERole roles[] = {eConsole, eMultimedia};
    for (ERole role : roles) {
        ComPtr<IMMDevice> def;
        if (SUCCEEDED(e->GetDefaultAudioEndpoint(eRender, role, &def)) && def && !IsKnownMicFeedEndpoint(def.Get())) {
            return def;
        }
    }
    ComPtr<IMMDeviceCollection> col;
    if (SUCCEEDED(e->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col)) && col) {
        UINT count = 0;
        if (SUCCEEDED(col->GetCount(&count))) {
            for (UINT i = 0; i < count; ++i) {
                ComPtr<IMMDevice> d;
                if (SUCCEEDED(col->Item(i, &d)) && d && !IsKnownMicFeedEndpoint(d.Get())) return d;
            }
        }
    }
    return nullptr;
}

std::wstring DeviceId(IMMDevice* d) {
    LPWSTR id = nullptr;
    std::wstring out;
    if (d && SUCCEEDED(d->GetId(&id))) {
        out = id;
        CoTaskMemFree(id);
    }
    return out;
}

// The Windows volume and mute of an endpoint, as a gain for the samples. RinCast's driver
// reports its volume controls as hardware that it never applies, and loopback records a
// speaker before its volume anyway: without this the sliders and volume keys do nothing.
class EndpointVolume {
   public:
    void Open(IMMDevice* device) {
        m_volume.Reset();
        m_nextRead = 0;
        m_target = m_gain = 1.f;
        if (device) device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, &m_volume);
    }
    // Per sample; follows changes over ~20 ms so they don't click.
    // Snap inside -100 dB to avoid x86 subnormal float slowdowns when muted.
    float Next() {
        const float diff = m_target - m_gain;
        if (std::fabs(diff) < 1e-5f) {
            m_gain = m_target;
        } else {
            m_gain += diff * 0.002f;
        }
        return m_gain;
    }
    // Reads the setting at most 10 times a second.
    void Update() {
        const int64_t now = rc::NowNs();
        if (!m_volume || now < m_nextRead) return;
        m_nextRead = now + 100'000'000;
        BOOL mute = FALSE;
        float scalar = 1, db = 0;
        if (FAILED(m_volume->GetMute(&mute)) || FAILED(m_volume->GetMasterVolumeLevelScalar(&scalar)) ||
            FAILED(m_volume->GetMasterVolumeLevel(&db)))
            return;
        if (!std::isfinite(scalar) || !std::isfinite(db)) return;
        const float linear = std::pow(10.f, db / 20.f);
        m_target = mute || scalar <= 0.f || !std::isfinite(linear) ? 0.f : std::clamp(linear, 0.f, 1.f);
    }

   private:
    ComPtr<IAudioEndpointVolume> m_volume;
    int64_t m_nextRead = 0;
    float m_target = 1.f, m_gain = 1.f;
};

bool EnvFlagOr(const char* name, bool fallback) {
    char buf[8] = {};
    const DWORD n = GetEnvironmentVariableA(name, buf, sizeof(buf));
    if (n == 1 && (buf[0] == '0' || buf[0] == '1') && n >= 1) return buf[0] == '1';
    return fallback;
}

// Brings the virtual microphone's recording volume to 0 dB (unity) once when the mic link opens.
// Measured on Steam Streaming Microphone: the capture path applies this volume itself (loopback
// gain tracked 10^(dB/20)), and its scale is non-linear (-96..+30 dB: scalar 1.0 = +30 dB, scalar
// ~0.537 = 0 dB). Leaving it at 31% made every recording 0.383x quieter before the streamer's own
// gain even ran, and pushing it to 100% boosts by tens of times. With unity here, the headset's
// microphone slider (100% = 1x) is the single volume control. RINCAST_MIC_UNITY_VOLUME=0 disables.
void NormalizeCaptureVolumeToZeroDb(IMMDevice* device) {
    if (!device || !EnvFlagOr("RINCAST_MIC_UNITY_VOLUME", true)) return;
    ComPtr<IAudioEndpointVolume> v;
    if (FAILED(device->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr, &v)) || !v) return;
    float origScalar = 1.f, origDb = 0.f;
    if (FAILED(v->GetMasterVolumeLevelScalar(&origScalar)) || FAILED(v->GetMasterVolumeLevel(&origDb))) return;
    if (rc::IsUnityLevelWithinTolerance(origDb)) return;
    rc::UnityScalarSearch search;
    for (;;) {
        const double s = search.NextScalar();
        if (FAILED(v->SetMasterVolumeLevelScalar(static_cast<float>(s), nullptr))) break;
        float db = 0.f;
        if (FAILED(v->GetMasterVolumeLevel(&db))) break;
        if (!search.Observe(s, static_cast<double>(db))) break;
    }
    const double best = search.BestScalar(origScalar);
    if (FAILED(v->SetMasterVolumeLevelScalar(static_cast<float>(best), nullptr))) return;
    float finalDb = 0.f, finalScalar = static_cast<float>(best);
    v->GetMasterVolumeLevelScalar(&finalScalar);
    v->GetMasterVolumeLevel(&finalDb);
    if (rc::IsUnityLevelWithinTolerance(finalDb)) {
        RC_LOGI("MicPlayer: virtual microphone Windows recording volume was %.2f dB, set to unity (%.2f dB, scalar %.3f); "
                "headset mic slider 100%% now means 1x", origDb, finalDb, finalScalar);
    } else {
        v->SetMasterVolumeLevelScalar(origScalar, nullptr);
        RC_LOGW("MicPlayer: could not set virtual microphone volume to 0 dB (was %.2f dB, got %.2f dB); restored previous setting",
                origDb, finalDb);
    }
}

// The Windows defaults RinCast replaced, per direction and role, and the device it put in
// their place. They're also kept in a file: when the streamer is killed (by the installer
// during an update, a crash, Task Manager), the next start still puts them back. Before,
// they lived only in memory, and a killed streamer left Steam's devices as the defaults
// for good, so other apps such as Virtual Desktop and VRChat recorded the wrong microphone.
struct Replaced {
    std::wstring previous[ERole_enum_count];  // empty: that role already was ours
    std::wstring ours;
};
std::mutex g_defaultsMutex;
Replaced g_replaced[2];  // eRender, eCapture
bool g_loaded = false;

std::filesystem::path DefaultsFile() { return DataDir() / "replaced-audio-defaults.txt"; }

std::vector<std::filesystem::path> AllDefaultsFiles() {
    std::vector<std::filesystem::path> paths;
    auto add = [&](const std::filesystem::path& p) {
        if (p.empty()) return;
        for (const auto& existing : paths)
            if (existing == p) return;
        paths.push_back(p);
    };
    add(DefaultsFile());
    wchar_t localBuf[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localBuf, MAX_PATH) > 0)
        add(std::filesystem::path(localBuf) / L"RinCast" / L"replaced-audio-defaults.txt");
    wchar_t progDataBuf[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"ProgramData", progDataBuf, MAX_PATH) > 0)
        add(std::filesystem::path(progDataBuf) / L"RinCast" / L"replaced-audio-defaults.txt");
    else
        add(std::filesystem::path(L"C:\\ProgramData\\RinCast\\replaced-audio-defaults.txt"));
    return paths;
}

bool ParseStrictInt(const std::string& s, int& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    const long v = std::strtol(s.c_str(), &end, 10);
    if (!end || *end != '\0') return false;
    out = int(v);
    return true;
}

void SleepInterruptible(const std::atomic<bool>& running, int totalMs) {
    for (int elapsed = 0; elapsed < totalMs && running.load(std::memory_order_relaxed); elapsed += 50) {
        rc::SleepMs(std::min(50, totalMs - elapsed));
    }
}

struct ScopedHandle {
    HANDLE h = nullptr;
    ~ScopedHandle() { Reset(); }
    void Reset() {
        if (h) {
            CloseHandle(h);
            h = nullptr;
        }
    }
    explicit operator bool() const { return h != nullptr; }
};

bool EnvFlagEnabled(const wchar_t* name) {
    wchar_t buf[32]{};
    const DWORD cap = DWORD(sizeof(buf) / sizeof(buf[0]));
    const DWORD n = GetEnvironmentVariableW(name, buf, cap);
    return n == 1 && buf[0] == L'1';
}

// Smooth fractional-rate drift correction in the headset-mic jitter buffer: default
// on; set RINCAST_AUDIO_DRIFT_SMOOTH=0 to fall back to the legacy 1% step path.
bool IsAudioDriftSmoothEnabled() {
#if defined(_WIN32)
    char val[32] = {};
    const DWORD len = GetEnvironmentVariableA("RINCAST_AUDIO_DRIFT_SMOOTH", val, DWORD(sizeof(val)));
    if (len == 0 || len >= DWORD(sizeof(val))) return true;
    return !(val[0] == '0' || val[0] == 'f' || val[0] == 'F' || val[0] == 'n' || val[0] == 'N');
#else
    const char* val = std::getenv("RINCAST_AUDIO_DRIFT_SMOOTH");
    if (!val || !val[0]) return true;
    return !(val[0] == '0' || val[0] == 'f' || val[0] == 'F' || val[0] == 'n' || val[0] == 'N');
#endif
}

// Fade-out at an underrun cut and fade-in on the recovery after it in the headset-mic
// jitter buffer: default on; set RINCAST_AUDIO_UNDERRUN_FADE=0 to disable.
bool IsAudioUnderrunFadeEnabled() {
#if defined(_WIN32)
    char val[32] = {};
    const DWORD len = GetEnvironmentVariableA("RINCAST_AUDIO_UNDERRUN_FADE", val, DWORD(sizeof(val)));
    if (len == 0 || len >= DWORD(sizeof(val))) return true;
    return !(val[0] == '0' || val[0] == 'f' || val[0] == 'F' || val[0] == 'n' || val[0] == 'N');
#else
    const char* val = std::getenv("RINCAST_AUDIO_UNDERRUN_FADE");
    if (!val || !val[0]) return true;
    return !(val[0] == '0' || val[0] == 'f' || val[0] == 'F' || val[0] == 'n' || val[0] == 'N');
#endif
}

// Application-layer mic redundancy (10 ms time-diverse copy): default on; set
// RINCAST_MIC_REDUNDANCY=0 to disable.
bool IsMicRedundancyEnabled() {
#if defined(_WIN32)
    char val[32] = {};
    const DWORD len = GetEnvironmentVariableA("RINCAST_MIC_REDUNDANCY", val, DWORD(sizeof(val)));
    if (len == 0 || len >= DWORD(sizeof(val))) return true;
    return !(val[0] == '0' || val[0] == 'f' || val[0] == 'F' || val[0] == 'n' || val[0] == 'N');
#else
    const char* val = std::getenv("RINCAST_MIC_REDUNDANCY");
    if (!val || !val[0]) return true;
    return !(val[0] == '0' || val[0] == 'f' || val[0] == 'F' || val[0] == 'n' || val[0] == 'N');
#endif
}

bool LoadReplacedFrom(const std::filesystem::path& path, Replaced (&out)[2]) {
    std::vector<uint8_t> bytes;
    if (!ReadFileBytes(path, bytes)) return false;
    std::istringstream in(std::string(bytes.begin(), bytes.end()));
    std::string flow, key, id;
    bool any = false;
    while (in >> flow >> key >> id) {
        int f = -1;
        if (!ParseStrictInt(flow, f) || f < 0 || f > 1) continue;
        int role = -1;
        if (key == "ours") {
            out[f].ours = Widen(id);
            any = true;
        } else if (ParseStrictInt(key, role) && role >= 0 && role < ERole_enum_count) {
            out[f].previous[role] = Widen(id);
            any = true;
        }
    }
    return any;
}

// Lines: "<flow> ours <id>" and "<flow> <role> <id>"; endpoint IDs are ASCII.
void SaveReplaced() {
    std::string out;
    for (int flow = 0; flow < 2; flow++) {
        const Replaced& r = g_replaced[flow];
        if (r.ours.empty()) continue;
        out += std::to_string(flow) + " ours " + Narrow(r.ours) + "\n";
        for (int role = 0; role < ERole_enum_count; role++)
            if (!r.previous[role].empty()) out += std::to_string(flow) + " " + std::to_string(role) + " " + Narrow(r.previous[role]) + "\n";
    }
    std::error_code ec;
    if (out.empty()) std::filesystem::remove(DefaultsFile(), ec);
    else WriteFileAtomic(DefaultsFile(), out);
}

void LoadReplaced() {
    if (g_loaded) return;
    g_loaded = true;
    LoadReplacedFrom(DefaultsFile(), g_replaced);
}

ComPtr<IPolicyConfig> PolicyConfig() {
    ComPtr<IPolicyConfig> policy;
    CoCreateInstance(CLSID_PolicyConfigClient, nullptr, CLSCTX_ALL, __uuidof(IPolicyConfig),
                     reinterpret_cast<void**>(policy.GetAddressOf()));
    return policy;
}

std::wstring DefaultId(IMMDeviceEnumerator* e, EDataFlow flow, ERole role) {
    ComPtr<IMMDevice> d;
    return SUCCEEDED(e->GetDefaultAudioEndpoint(flow, role, &d)) ? DeviceId(d.Get()) : std::wstring();
}

// Converts any WASAPI mix format frame to stereo float.
struct FormatReader {
    WORD channels = 2;
    bool isFloat = true;
    WORD bits = 32;
    void Init(const WAVEFORMATEX* f) {
        if (!f) { channels = 0; bits = 0; isFloat = false; return; }
        channels = f->nChannels;
        bits = f->wBitsPerSample;
        isFloat = f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT && bits == 32;
        if (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE) {
            // A90: the second call site copies only sizeof(WAVEFORMATEX)+cbSize
            // bytes into a vector. Without this check a malformed or old driver
            // format that claims EXTENSIBLE with cbSize < 22 makes reading
            // SubFormat a heap out-of-bounds read. Unknown/unsafe -> treat as
            // integer PCM, which ToS16 can clamp; treating unknown bits as
            // float would decode integer bit patterns into ear-splitting noise.
            if (f->cbSize >= sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX)) {
                const auto* ext = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(f);
                isFloat = ext->SubFormat == KSDATAFORMAT_SUBTYPE_IEEE_FLOAT && bits == 32;
            } else {
                isFloat = false;
            }
        }
    }
    float Sample(const uint8_t* frame, int ch) const {
        if (ch >= channels) return 0;
        // A90: only a 32-bit float format may be read as a float. A format that
        // declares float with any other bit width would index by the wrong size.
        if (isFloat && bits == 32) return reinterpret_cast<const float*>(frame)[ch];
        if (bits == 16) return reinterpret_cast<const int16_t*>(frame)[ch] / 32768.f;
        if (bits == 32) return float(reinterpret_cast<const int32_t*>(frame)[ch] / 2147483648.0);
        if (bits == 24) {
            const uint8_t* p = frame + ch * 3;
            const int32_t v = (int32_t(p[0]) << 8 | int32_t(p[1]) << 16 | int32_t(p[2]) << 24) >> 8;
            return v / 8388608.f;
        }
        return 0;
    }
    void Stereo(const uint8_t* frame, float& l, float& r) const {
        if (channels == 1) {
            l = r = Sample(frame, 0);
            return;
        }
        l = Sample(frame, 0);
        r = Sample(frame, 1);
        if (channels >= 6) {  // 5.1/7.1: fold centre and surrounds
            const float c = Sample(frame, 2) * 0.707f;
            l += c + Sample(frame, 4) * 0.5f;
            r += c + Sample(frame, 5) * 0.5f;
            if (channels >= 8) {
                l += Sample(frame, 6) * 0.5f;
                r += Sample(frame, 7) * 0.5f;
            }
        }
    }
};

inline int16_t FloatToS16Clamped(float v) {
    if (!std::isfinite(v)) return 0;
    return int16_t(std::clamp(int(std::lrintf(v * 32767.f)), -32768, 32767));
}

inline int16_t ToS16(float v) {
    // Smooth C1 soft-limiter above -0.9 dBFS protects 5.1/7.1 downmixes and hot WASAPI float
    // mixer peaks from harsh digital clipping while remaining bit-exact linear below 0.90.
    return FloatToS16Clamped(rc::SoftLimitSample(v, 0.90f));
}

// Virtual microphones loop their render side into their capture side as raw bytes,
// without converting. Steam's ships playing stereo 48 kHz and recording mono 44.1 kHz,
// so the voice came out at less than half its pitch with 400+ ms of growing delay
// (measured with audio-check --mic-test steam). Give both sides the same default format,
// as the Sound control panel would: then the audio passes through unchanged.
void MatchMicFormats(const std::wstring& feedName, const std::wstring& micName) {
    auto feed = FindEndpoint(eRender, feedName.c_str());
    auto mic = micName.empty() ? nullptr : FindEndpoint(eCapture, micName.c_str());
    if (!feed || !mic) return;
    auto mixOf = [](IMMDevice* d, UINT& rate, UINT& ch) {
        ComPtr<IAudioClient> c;
        WAVEFORMATEX* f = nullptr;
        // A90: the other two GetMixFormat call sites in this file both pair the
        // HRESULT check with a null check; keep that rule here too (a driver shim
        // returning S_OK + nullptr would otherwise crash on the next line).
        if (FAILED(d->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &c)) || FAILED(c->GetMixFormat(&f)) || !f)
            return false;
        rate = f->nSamplesPerSec;
        ch = f->nChannels;
        CoTaskMemFree(f);
        return true;
    };
    UINT fr = 0, fc = 0, mr = 0, mc = 0;
    if (!mixOf(feed.Get(), fr, fc) || !mixOf(mic.Get(), mr, mc) || (fr == mr && fc == mc)) return;
    ComPtr<IPolicyConfig> policy;
    if (FAILED(CoCreateInstance(CLSID_PolicyConfigClient, nullptr, CLSCTX_ALL, __uuidof(IPolicyConfig),
                                reinterpret_cast<void**>(policy.GetAddressOf()))))
        return;
    auto make = [](WORD bits, bool isFloat) {
        WAVEFORMATEXTENSIBLE f{};
        f.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
        f.Format.nChannels = 2;
        f.Format.nSamplesPerSec = 48000;
        f.Format.wBitsPerSample = bits;
        f.Format.nBlockAlign = WORD(2 * bits / 8);
        f.Format.nAvgBytesPerSec = 48000 * f.Format.nBlockAlign;
        f.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
        f.Samples.wValidBitsPerSample = bits;
        f.dwChannelMask = SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT;
        f.SubFormat = isFloat ? KSDATAFORMAT_SUBTYPE_IEEE_FLOAT : KSDATAFORMAT_SUBTYPE_PCM;
        return f;
    };
    WAVEFORMATEXTENSIBLE device = make(16, false), mix = make(32, true);
    const HRESULT a = policy->SetDeviceFormat(DeviceId(feed.Get()).c_str(), &device.Format, &mix.Format);
    const HRESULT b = policy->SetDeviceFormat(DeviceId(mic.Get()).c_str(), &device.Format, &mix.Format);
    if (SUCCEEDED(a) && SUCCEEDED(b))
        RC_LOGI("Microphone: %ls played %u Hz / %u ch but recorded %u Hz / %u ch; set both to 48 kHz stereo",
                micName.c_str(), fr, fc, mr, mc);
    else
        RC_LOGW("Microphone: %ls plays %u Hz / %u ch but records %u Hz / %u ch and its format couldn't be changed "
                "(0x%08lx, 0x%08lx); voices will sound wrong. Set both to the same format in the Sound control panel.",
                micName.c_str(), fr, fc, mr, mc, unsigned long(a), unsigned long(b));
}

// The UI's level meters (level_meter.h): switched off, and so not one instruction of work in
// the audio threads, until the Audio page asks. Kept always is only the ten-second log's level
// (audio::LevelWindow), which is a comparison a sample.
std::atomic<bool> g_levelMetersEnabled{false};
audio::PeakAccumulator g_speakerPeak;
audio::PeakAccumulator g_micPeak;

}  // namespace

namespace audio {

const DeviceNames& Names(DeviceSet set) {
    static const DeviceNames rincast{L"RinCast Speaker", L"RinCast Microphone", L"RinCast Microphone Feed"};
    // Steam's microphone driver exposes a render and a capture endpoint with the same name.
    static const DeviceNames steam{L"Steam Streaming Speakers", L"Steam Streaming Microphone",
                                   L"Steam Streaming Microphone"};
    return set == DeviceSet::Steam ? steam : rincast;
}

DriverStatus QueryDriver(DeviceSet set) {
    ScopedCoInit com;
    const DeviceNames& n = Names(set);
    DriverStatus s;
    s.speaker = FindEndpoint(eRender, n.speaker) != nullptr;
    s.microphone = FindEndpoint(eCapture, n.mic) != nullptr;
    s.microphoneFeed = FindEndpoint(eRender, n.micFeed) != nullptr;
    return s;
}

Route ResolveRoute(const std::string& preference) {
    std::vector<DeviceSet> order;
    if (preference == "rincast") order = {DeviceSet::RinCast};
    else if (preference == "steam") order = {DeviceSet::Steam};
    else if (preference != "system") order = {DeviceSet::RinCast, DeviceSet::Steam};  // auto
    Route r;
    for (DeviceSet set : order) {
        const DriverStatus st = QueryDriver(set);
        const DeviceNames& n = Names(set);
        const char* key = set == DeviceSet::Steam ? "steam" : "rincast";
        if (!r.speaker && st.speaker) {
            r.speaker = n.speaker;
            r.speakerSet = key;
        }
        if (!r.micFeed && st.microphone && st.microphoneFeed) {
            r.mic = n.mic;
            r.micFeed = n.micFeed;
            r.micSet = key;
        }
    }
    return r;
}

void SwitchDefaults(const Route& route, bool speaker, bool microphone,
                    const std::atomic<bool>* abortFlag) {
    ScopedCoInit com;
    std::lock_guard lock(g_defaultsMutex);
    // Re-check under g_defaultsMutex so a late worker linearized after RestoreDefaults() cannot
    // switch the user's default endpoints back to virtual devices for a closed session.
    if (abortFlag && abortFlag->load(std::memory_order_acquire)) return;
    LoadReplaced();
    auto e = Enumerator();
    auto policy = PolicyConfig();
    if (!e || !policy) return;
    auto take = [&](EDataFlow flow, const wchar_t* name) {
        auto device = FindEndpoint(flow, name);
        if (!device) return;
        const std::wstring id = DeviceId(device.Get());
        Replaced& r = g_replaced[flow];
        // The first switch remembers what was there; later ones (a new session, other
        // settings) keep that, so "previous" is never one of our own devices.
        if (r.ours.empty()) {
            for (int role = 0; role < ERole_enum_count; role++) {
                const std::wstring current = DefaultId(e.Get(), flow, ERole(role));
                r.previous[role] = current != id ? current : std::wstring();
            }
        }
        r.ours = id;
        SaveReplaced();  // before changing anything, so a kill in between still restores
        for (int role = 0; role < ERole_enum_count; role++) policy->SetDefaultEndpoint(id.c_str(), ERole(role));
    };
    if (speaker && route.speaker) take(eRender, route.speaker);
    if (microphone && route.mic) take(eCapture, route.mic);
}

void RestoreDefaults() {
    ScopedCoInit com;
    std::lock_guard lock(g_defaultsMutex);
    LoadReplaced();
    auto e = Enumerator();
    auto policy = PolicyConfig();
    if (!e || !policy) {
        RC_LOGW("Audio: couldn't acquire audio policy interface; keeping saved defaults for later restore");
        return;
    }
    auto restoreSet = [&](Replaced (&set)[2], bool& allOk, bool& restoredAnyInSet) -> bool {
        allOk = true;
        restoredAnyInSet = false;
        if (set[0].ours.empty() && set[1].ours.empty()) return false;
        bool changed = false;
        for (int flow = 0; flow < 2 && e && policy; flow++) {
            Replaced& r = set[flow];
            for (int role = 0; role < ERole_enum_count; role++) {
                if (r.previous[role].empty()) continue;
                // Only where our device is still the default: one the user picked meanwhile stays,
                // and stale saved state for that role is cleared so future sessions don't overwrite it.
                if (DefaultId(e.Get(), EDataFlow(flow), ERole(role)) != r.ours) {
                    r.previous[role].clear();
                    changed = true;
                    continue;
                }
                const HRESULT hr = policy->SetDefaultEndpoint(r.previous[role].c_str(), ERole(role));
                if (FAILED(hr)) {
                    allOk = false;
                    RC_LOGW("Audio: couldn't restore the previous default device (0x%08lx)", static_cast<unsigned long>(hr));
                } else {
                    r.previous[role].clear();
                    changed = true;
                    restoredAnyInSet = true;
                }
            }
            bool anyRemaining = false;
            for (int role = 0; role < ERole_enum_count; role++) {
                if (!r.previous[role].empty()) anyRemaining = true;
            }
            if (!anyRemaining && !r.ours.empty()) {
                r.ours.clear();
                changed = true;
            }
        }
        return changed;
    };
    bool restoredAny = false;
    bool memAllOk = true;
    bool memRestored = false;
    if (restoreSet(g_replaced, memAllOk, memRestored)) {
        SaveReplaced();
        if (memRestored) restoredAny = true;
    }
    // Also check both %LOCALAPPDATA%\RinCast and %ProgramData%\RinCast so uninstall/recovery
    // restores defaults regardless of whether the streamer ran under user or SYSTEM context.
    const std::filesystem::path selfFile = DefaultsFile();
    for (const auto& path : AllDefaultsFiles()) {
        if (path == selfFile) continue;
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) continue;
        Replaced fileSet[2]{};
        bool fileAllOk = true;
        bool fileRestored = false;
        if (LoadReplacedFrom(path, fileSet) && restoreSet(fileSet, fileAllOk, fileRestored)) {
            if (fileAllOk) {
                std::filesystem::remove(path, ec);
                if (fileRestored) restoredAny = true;
            }
        }
    }
    if (restoredAny) RC_LOGI("Audio: restored the Windows default devices");
}

void SetLevelMetersEnabled(bool enabled) {
    g_levelMetersEnabled.store(enabled, std::memory_order_relaxed);
}

void ResetLevelMeters() {
    g_speakerPeak.Reset();
    g_micPeak.Reset();
}

float TakeSpeakerPeak() { return g_speakerPeak.Take(); }

float TakeMicPeak() { return g_micPeak.Take(); }

}  // namespace audio

// ---------------------------------------------------------------------------
// PC audio -> headset
// ---------------------------------------------------------------------------

bool AudioStreamer::Start(rc::Connection* connection, const wchar_t* speakerName, int bitrate) {
    Stop();
    m_connection = connection;
    m_speakerName = speakerName ? speakerName : L"";
    m_bitrate = bitrate;
    m_running = true;
    m_thread = std::thread([this] { Run(); });
    return true;
}

void AudioStreamer::Stop() {
    m_running = false;
    if (m_thread.joinable()) m_thread.join();
}

void AudioStreamer::Run() {
    ScopedCoInit com;
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);

    rc::AudioEncoder encoder;
    if (!encoder.Init(rc::kAudioSampleRate, 2, m_bitrate, true)) {
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
        return;
    }
    constexpr int kFrame = 480;  // 10 ms
    std::vector<int16_t> pcm;
    pcm.reserve(kFrame * 2 * 4);
    uint8_t packet[1500];
    uint32_t seq = 0;

    while (m_running) {
        ComPtr<IMMDevice> device;
        bool usingPinned = false;
        if (!m_speakerName.empty()) {
            device = FindEndpoint(eRender, m_speakerName.c_str());
            usingPinned = (device != nullptr);
        }
        if (!device) {
            device = FindFallbackRenderEndpoint();
        }
        if (!device) {
            SleepInterruptible(m_running, 1000);
            continue;
        }
        const std::wstring deviceId = DeviceId(device.Get());
        // Declared before client/capture so destruction always releases IAudioClient before CloseHandle.
        ScopedHandle event;
        ComPtr<IAudioClient> client;
        if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client))) {
            SleepInterruptible(m_running, 1000);
            continue;
        }
        WAVEFORMATEX* mix = nullptr;
        const HRESULT mixHr = client->GetMixFormat(&mix);
        if (FAILED(mixHr) || !mix) {
            RC_LOGW("Audio loopback mix format unavailable: %s", HResultString(mixHr).c_str());
            SleepInterruptible(m_running, 1000);
            continue;
        }
        FormatReader reader;
        reader.Init(mix);
        const UINT sampleRate = mix->nSamplesPerSec;
        const UINT blockAlign = mix->nBlockAlign;
        const UINT minBlockAlign = UINT(reader.channels) * UINT(reader.bits / 8);
        if (sampleRate == 0 || reader.channels == 0 || blockAlign == 0 || blockAlign < minBlockAlign) {
            RC_LOGW("Audio loopback invalid mix format (rate=%u ch=%u bits=%u align=%u)", sampleRate,
                    unsigned(reader.channels), unsigned(reader.bits), blockAlign);
            CoTaskMemFree(mix);
            SleepInterruptible(m_running, 1000);
            continue;
        }
        const double ratio = double(sampleRate) / rc::kAudioSampleRate;
        char hqEnv[8] = {};
        const bool hqResample =
            GetEnvironmentVariableA("RINCAST_AUDIO_HQ_RESAMPLE", hqEnv, sizeof(hqEnv)) > 0 &&
            hqEnv[0] == '1' && hqEnv[1] == '\0';
        rc::AudioResampler hqResampler;
        if (hqResample && sampleRate != rc::kAudioSampleRate) {
            hqResampler.Configure(sampleRate, rc::kAudioSampleRate, 2);
        }
        const bool wantPoll = EnvFlagEnabled(L"RINCAST_AUDIO_POLL");
        bool useEventDriven = !wantPoll;
        HRESULT hr = E_FAIL;
        if (useEventDriven) {
            event.h = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            if (event) {
                hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                        AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 200000, 0,
                                        mix, nullptr);
                if (SUCCEEDED(hr)) hr = client->SetEventHandle(event.h);
                if (FAILED(hr)) {
                    RC_LOGW("Audio loopback event-driven init failed (%s); falling back to polling",
                            HResultString(hr).c_str());
                    client.Reset();
                    event.Reset();
                    useEventDriven = false;
                    hr = device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client);
                }
            } else {
                RC_LOGW("Audio loopback CreateEventW failed (err=%lu); falling back to polling",
                        static_cast<unsigned long>(GetLastError()));
                useEventDriven = false;
                hr = S_OK;
            }
        }
        if (!useEventDriven && (wantPoll || SUCCEEDED(hr))) {
            hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_LOOPBACK, 200000, 0, mix, nullptr);
        }
        CoTaskMemFree(mix);
        ComPtr<IAudioCaptureClient> capture;
        if (FAILED(hr) || FAILED(hr = client->GetService(IID_PPV_ARGS(&capture))) || FAILED(hr = client->Start())) {
            RC_LOGW("Audio loopback init failed: %s", HResultString(hr).c_str());
            capture.Reset();
            client.Reset();
            event.Reset();
            SleepInterruptible(m_running, 1000);
            continue;
        }
        const std::string endpointName = Narrow(FriendlyName(device.Get()));
        RC_LOGI("Streaming audio from %s (pinned=%d, mode=%s, %u Hz, %u ch, %u-bit%s)", endpointName.c_str(),
                int(usingPinned), useEventDriven ? "event" : "poll", sampleRate, unsigned(reader.channels),
                unsigned(reader.bits), reader.isFloat ? "f" : "");
        EndpointVolume volume;
        volume.Open(device.Get());
        double resamplePos = 0;
        float lastL = 0, lastR = 0;
        int64_t lastDeviceCheck = rc::NowNs();
        int64_t lastAudioDiagNs = lastDeviceCheck;
        int64_t lastCaptureReadNs = 0;
        int64_t diagIntervalSumNs = 0;
        int64_t diagIntervalMaxNs = 0;
        uint64_t diagIntervalCount = 0;
        uint64_t diagTimeouts = 0;
        uint64_t diagTxPkts = 0;
        uint64_t diagTxBytes = 0;
        uint64_t diagTotalReads = 0;
        uint64_t diagSilentReads = 0;
        uint64_t diagBacklogDrops = 0;
        uint64_t diagDroppedMs = 0;
        audio::LevelWindow levelWindow;  // for the ten-second line: how loud, how much at full scale
        std::wstring ignoredMicFeedDefaultId;
        constexpr DWORD kEventWaitMs = 100;

        while (m_running) {
            bool timedOut = false;
            if (useEventDriven) {
                const DWORD waitRes = WaitForSingleObject(event.h, kEventWaitMs);
                if (waitRes == WAIT_FAILED) {
                    RC_LOGW("Audio loopback WaitForSingleObject failed (err=%lu); recovering",
                            static_cast<unsigned long>(GetLastError()));
                    break;
                }
                timedOut = (waitRes == WAIT_TIMEOUT);
            } else {
                rc::SleepMs(3);
            }
            if (!m_running) break;
            // Follow default-device changes when not pinned to the target speaker, and
            // switch back promptly if the requested virtual speaker becomes available.
            if (!usingPinned && rc::NowNs() - lastDeviceCheck > 2'000'000'000LL) {
                lastDeviceCheck = rc::NowNs();
                if (!m_speakerName.empty() && FindEndpoint(eRender, m_speakerName.c_str())) {
                    RC_LOGI("Audio loopback: switching from '%s' to requested virtual speaker", endpointName.c_str());
                    break;
                }
                ComPtr<IMMDevice> def;
                if (auto e = Enumerator();
                    e && SUCCEEDED(e->GetDefaultAudioEndpoint(eRender, eConsole, &def)) && def) {
                    const std::wstring defId = DeviceId(def.Get());
                    if (!defId.empty() && defId != deviceId) {
                        if (!IsKnownMicFeedEndpoint(def.Get())) {
                            RC_LOGI("Audio loopback: default render endpoint changed away from '%s'; switching",
                                    endpointName.c_str());
                            break;
                        }
                        if (defId != ignoredMicFeedDefaultId) {
                            ignoredMicFeedDefaultId = defId;
                            RC_LOGW("Audio loopback: ignoring default render switch to mic-feed endpoint '%s'; keeping '%s'",
                                    Narrow(FriendlyName(def.Get())).c_str(), endpointName.c_str());
                        }
                    } else {
                        ignoredMicFeedDefaultId.clear();
                    }
                }
            }
            UINT32 packetFrames = 0;
            if (const HRESULT pktHr = capture->GetNextPacketSize(&packetFrames); FAILED(pktHr)) {
                RC_LOGW("Audio loopback endpoint invalidated/lost ('%s'): %s; recovering", endpointName.c_str(),
                        HResultString(pktHr).c_str());
                break;  // device lost
            }
            bool deviceLost = false;
            bool gotPacket = false;
            while (packetFrames > 0) {
                BYTE* data = nullptr;
                UINT32 frames = 0;
                DWORD flags = 0;
                if (const HRESULT bufHr = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr); FAILED(bufHr)) {
                    RC_LOGW("Audio loopback GetBuffer lost ('%s'): %s; recovering", endpointName.c_str(),
                            HResultString(bufHr).c_str());
                    deviceLost = true;
                    break;
                }
                gotPacket = true;
                const bool silent = (flags & AUDCLNT_BUFFERFLAGS_SILENT) != 0 || !data;
                ++diagTotalReads;
                if (silent) ++diagSilentReads;
                volume.Update();
                if (sampleRate == rc::kAudioSampleRate) {
                    const size_t base = pcm.size();
                    pcm.resize(base + size_t(frames) * 2);
                    int16_t* dst = pcm.data() + base;
                    for (UINT32 i = 0; i < frames; i++) {
                        float l = 0, r = 0;
                        if (!silent) reader.Stereo(data + size_t(i) * blockAlign, l, r);
                        const float g = volume.Next();
                        dst[size_t(i) * 2] = ToS16(l * g);
                        dst[size_t(i) * 2 + 1] = ToS16(r * g);
                    }
                } else if (hqResample) {
                    // Polyphase windowed-sinc resampling to 48 kHz (RINCAST_AUDIO_HQ_RESAMPLE=1).
                    float outPairs[32 * 2];
                    for (UINT32 i = 0; i < frames; i++) {
                        float l = 0, r = 0;
                        if (!silent) reader.Stereo(data + size_t(i) * blockAlign, l, r);
                        const float g = volume.Next();
                        l *= g;
                        r *= g;
                        const int produced = hqResampler.PushStereoFrame(l, r, outPairs, 32);
                        for (int k = 0; k < produced; ++k) {
                            pcm.push_back(ToS16(outPairs[size_t(k) * 2]));
                            pcm.push_back(ToS16(outPairs[size_t(k) * 2 + 1]));
                        }
                    }
                } else {
                    // Linear resampling to 48 kHz.
                    for (UINT32 i = 0; i < frames; i++) {
                        float l = 0, r = 0;
                        if (!silent) reader.Stereo(data + size_t(i) * blockAlign, l, r);
                        const float g = volume.Next();
                        l *= g;
                        r *= g;
                        while (resamplePos < 1.0) {
                            pcm.push_back(ToS16(lastL + (l - lastL) * float(resamplePos)));
                            pcm.push_back(ToS16(lastR + (r - lastR) * float(resamplePos)));
                            resamplePos += ratio;
                        }
                        resamplePos -= 1.0;
                        lastL = l;
                        lastR = r;
                    }
                }
                capture->ReleaseBuffer(frames);
                if (FAILED(capture->GetNextPacketSize(&packetFrames))) {
                    deviceLost = true;
                    break;
                }
            }
            if (deviceLost) break;
            if (gotPacket) {
                const int64_t readNowNs = rc::NowNs();
                if (lastCaptureReadNs > 0) {
                    const int64_t dtNs = readNowNs - lastCaptureReadNs;
                    if (dtNs >= 0 && dtNs < 500'000'000LL) {
                        diagIntervalSumNs += dtNs;
                        if (dtNs > diagIntervalMaxNs) diagIntervalMaxNs = dtNs;
                        ++diagIntervalCount;
                    }
                }
                lastCaptureReadNs = readNowNs;
            } else if (timedOut) {
                ++diagTimeouts;
                lastCaptureReadNs = 0;
            }
            // Cap backlog at 100 ms: after a host stall or wake-up burst, drop stale
            // samples and keep the newest 20 ms so audio latency never stays stuck high.
            constexpr size_t kMaxBacklogSamples = size_t(kFrame) * 2 * 10;
            constexpr size_t kKeepSamples = size_t(kFrame) * 2 * 2;
            if (pcm.size() > kMaxBacklogSamples) {
                const size_t droppedSamples = pcm.size() - kKeepSamples;
                diagDroppedMs += uint64_t(droppedSamples / 2 * 1000 / rc::kAudioSampleRate);
                ++diagBacklogDrops;
                pcm.erase(pcm.begin(), pcm.end() - ptrdiff_t(kKeepSamples));
            }
            constexpr size_t kFrameSamples = size_t(kFrame) * 2;
            constexpr int64_t kFrameDurationNs = 10'000'000LL;
            const size_t readyFrames = pcm.size() / kFrameSamples;
            const int64_t burstNowNs = readyFrames ? rc::NowNs() : 0;
            size_t pcmOff = 0;
            const bool metersOn = g_levelMetersEnabled.load(std::memory_order_relaxed);
            for (size_t fi = 0; fi < readyFrames; ++fi) {
                rc::AudioPacketHeader h{};
                h.stream = uint8_t(rc::AudioStream::PcToHeadset);
                h.channels = 2;
                h.frameSamples = kFrame;
                h.sequence = ++seq;
                const int64_t frameTs = burstNowNs - int64_t(readyFrames - 1 - fi) * kFrameDurationNs;
                h.timestampNs = uint64_t(std::max<int64_t>(0, frameTs));
                uint64_t frameAtFullScale = 0;
                const float framePeak = audio::BlockLevel(pcm.data() + pcmOff, kFrameSamples, frameAtFullScale);
                if (metersOn) g_speakerPeak.Push(framePeak);
                levelWindow.Add(framePeak, frameAtFullScale);
                const int n = encoder.Encode(pcm.data() + pcmOff, kFrame, packet, sizeof(packet) - 64);
                if (n > 0 && m_connection) {
                    m_connection->Send2(rc::PacketType::Audio, &h, sizeof(h), packet, size_t(n));
                    ++diagTxPkts;
                    diagTxBytes += size_t(n);
                }
                pcmOff += kFrameSamples;
            }
            if (pcmOff > 0) pcm.erase(pcm.begin(), pcm.begin() + ptrdiff_t(pcmOff));
            const int64_t diagNow = rc::NowNs();
            if (diagNow - lastAudioDiagNs >= 10'000'000'000LL) {
                const double secs = double(diagNow - lastAudioDiagNs) / 1e9;
                const double kbps = secs > 0.0 ? double(diagTxBytes) * 8.0 / 1000.0 / secs : 0.0;
                const double avgIntMs =
                    diagIntervalCount > 0 ? double(diagIntervalSumNs) / double(diagIntervalCount) / 1e6 : 0.0;
                const double maxIntMs = double(diagIntervalMaxNs) / 1e6;
                RC_LOGI("AudioStreamer 10s: mode=%s tx=%llu pkts (%.1f kbps) silent=%llu/%llu backlogDrops=%llu (%llu ms) "
                        "capInt=%.2f/%.2fms timeouts=%llu level=%s dBFS clip=%llu",
                        useEventDriven ? "event" : "poll", static_cast<unsigned long long>(diagTxPkts), kbps,
                        static_cast<unsigned long long>(diagSilentReads),
                        static_cast<unsigned long long>(diagTotalReads),
                        static_cast<unsigned long long>(diagBacklogDrops),
                        static_cast<unsigned long long>(diagDroppedMs), avgIntMs, maxIntMs,
                        static_cast<unsigned long long>(diagTimeouts), levelWindow.PeakDbText().c_str(),
                        static_cast<unsigned long long>(levelWindow.AtCeiling()));
                levelWindow.Reset();
                diagTxPkts = diagTxBytes = diagTotalReads = diagSilentReads = diagBacklogDrops = diagDroppedMs = 0;
                diagIntervalSumNs = diagIntervalMaxNs = 0;
                diagIntervalCount = diagTimeouts = 0;
                lastAudioDiagNs = diagNow;
            }
        }
        client->Stop();
        capture.Reset();
        client.Reset();
        event.Reset();
    }
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
}

// ---------------------------------------------------------------------------
// Headset mic -> RinCast Microphone
// ---------------------------------------------------------------------------

bool MicPlayer::Start(const wchar_t* feedName, const wchar_t* micName, const std::string& micSet) {
    Stop();
    if (!feedName) return false;
    m_feedName = feedName;
    m_micName = micName ? micName : L"";
    m_micSet = micSet;
    {
        std::lock_guard lock(m_pushMutex);
        if (!m_decoder.Init(rc::kAudioSampleRate, 1)) return false;
        m_jitter.Configure(1, rc::kAudioSampleRate, 40, 200);  // target grows up to 100 ms; cap stale backlog at 200 ms
        m_driftSmoothEnabled = IsAudioDriftSmoothEnabled();
        m_jitter.SetDriftSmooth(m_driftSmoothEnabled);
        m_jitter.SetUnderrunFade(IsAudioUnderrunFadeEnabled());
        m_redundancyEnabled = IsMicRedundancyEnabled();
        m_redundancy.Clear();
        m_lastSeq = 0;
        m_lastUnderrunPrint = 0;
        m_redundancyRecovered.store(0, std::memory_order_relaxed);
        m_redundancyPkts.store(0, std::memory_order_relaxed);
        m_running = true;
    }
    try {
        m_thread = std::thread([this] { Run(); });
    } catch (...) {
        std::lock_guard lock(m_pushMutex);
        m_running = false;
        return false;
    }
    return true;
}

void MicPlayer::Stop() {
    {
        std::lock_guard lock(m_pushMutex);
        m_running = false;
    }
    if (m_thread.joinable()) m_thread.join();
}

void MicPlayer::PushPacket(const uint8_t* payload, size_t size) {
    if (!payload || size <= sizeof(rc::AudioPacketHeader)) return;
    std::lock_guard lock(m_pushMutex);
    if (!m_running) return;
    rc::AudioPacketHeader h;
    std::memcpy(&h, payload, sizeof(h));
    // A packet that arrives after a newer one is too late: its slot was already
    // concealed or skipped, and playing it now would scramble the speech.
    // (A big jump back or a >500 ms silence gap means the headset restarted its microphone.)
    const int64_t nowNs = rc::NowNs();
    const bool idleRestart = m_lastPacketNs > 0 && (nowNs - m_lastPacketNs) > 500'000'000LL;
    const int32_t ahead = int32_t(h.sequence - m_lastSeq);
    if (m_lastSeq && !idleRestart && ahead <= 0 && ahead > -50) return;
    if (m_lastSeq && (idleRestart || ahead <= 0)) {
        m_lastSeq = 0;
        m_redundancy.Clear();
        m_jitter.Clear();
    }
    m_lastPacketNs = nowNs;
    int16_t pcm[5760];
    // Conceal up to 5 lost packets (50 ms) with Opus PLC; after longer gaps just carry on.
    const uint32_t missing = (m_lastSeq && ahead > 1) ? uint32_t(ahead - 1) : 0;
    const uint32_t recoverCount = std::min<uint32_t>(missing, 5u);
    const int plcSamples = (h.frameSamples >= 120 && h.frameSamples <= 5760) ? int(h.frameSamples) : 480;
    for (uint32_t i = 0; i < recoverCount; i++) {
        // Check the redundancy cache for each missing sequence in chronological order
        // (up to MicRedundancyCache::kSlots frames) before falling back to Opus PLC.
        if (m_redundancyEnabled) {
            const uint32_t missingSeq = h.sequence - recoverCount + i;
            const uint8_t* cached = nullptr;
            uint16_t cachedSize = 0;
            if (m_redundancy.Take(missingSeq, &cached, &cachedSize)) {
                const int recovered = m_decoder.Decode(cached, int(cachedSize), pcm, 5760);
                if (recovered > 0) {
                    m_jitter.Push(pcm, recovered);
                    m_redundancyRecovered.fetch_add(1, std::memory_order_relaxed);
                    continue;
                }
            }
        }
        const int n = m_decoder.Decode(nullptr, 0, pcm, plcSamples);
        if (n > 0) m_jitter.Push(pcm, n);
    }
    m_lastSeq = h.sequence;
    const int n = m_decoder.Decode(payload + sizeof(h), int(size - sizeof(h)), pcm, 5760);
    if (n > 0) m_jitter.Push(pcm, n);
}

void MicPlayer::PushRedundancy(const uint8_t* payload, size_t size) {
    if (!payload || size <= sizeof(rc::AudioPacketHeader)) return;
    std::lock_guard lock(m_pushMutex);
    if (!m_running || !m_redundancyEnabled) return;
    rc::AudioPacketHeader h;
    std::memcpy(&h, payload, sizeof(h));
    if (m_redundancy.Store(h, payload + sizeof(h), size - sizeof(h)))
        m_redundancyPkts.fetch_add(1, std::memory_order_relaxed);
}

void MicPlayer::Run() {
    ScopedCoInit com;
    DWORD taskIndex = 0;
    HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
    while (m_running) {
        auto device = FindEndpoint(eRender, m_feedName.c_str());
        if (!device) {
            m_available = false;
            SleepInterruptible(m_running, 2000);
            continue;
        }
        MatchMicFormats(m_feedName, m_micName);
        ComPtr<IAudioClient> client;
        if (FAILED(device->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, &client))) {
            SleepInterruptible(m_running, 1000);
            continue;
        }
        WAVEFORMATEX* mix = nullptr;
        const HRESULT mixHr = client->GetMixFormat(&mix);
        if (FAILED(mixHr) || !mix) {
            RC_LOGW("Microphone mix format unavailable: %s", HResultString(mixHr).c_str());
            SleepInterruptible(m_running, 1000);
            continue;
        }
        HANDLE event = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!event) {
            CoTaskMemFree(mix);
            SleepInterruptible(m_running, 1000);
            continue;
        }
        const auto* m = reinterpret_cast<const uint8_t*>(mix);
        const std::vector<uint8_t> format(m, m + sizeof(WAVEFORMATEX) + mix->cbSize);
        HRESULT hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, 100000, 0, mix, nullptr);
        if (SUCCEEDED(hr)) hr = client->SetEventHandle(event);
        CoTaskMemFree(mix);
        const auto* wf = reinterpret_cast<const WAVEFORMATEX*>(format.data());
        FormatReader fmt;
        fmt.Init(wf);
        const UINT channels = wf->nChannels;
        const UINT rate = wf->nSamplesPerSec;
        const UINT blockAlign = wf->nBlockAlign;
        const UINT minBlockAlign = channels * UINT(fmt.bits / 8);
        ComPtr<IAudioRenderClient> render;
        UINT32 bufferFrames = 0;
        if (FAILED(hr) || !client || rate == 0 || channels == 0 || blockAlign == 0 || blockAlign < minBlockAlign ||
            FAILED(client->GetService(IID_PPV_ARGS(&render))) || FAILED(client->GetBufferSize(&bufferFrames)) ||
            bufferFrames == 0) {
            render.Reset();
            client.Reset();
            CloseHandle(event);
            SleepInterruptible(m_running, 1000);
            continue;
        }
        m_jitter.Clear();
        if (FAILED(client->Start())) {
            m_available = false;
            render.Reset();
            client.Reset();
            CloseHandle(event);
            SleepInterruptible(m_running, 1000);
            continue;
        }
        const std::string feedFriendly = Narrow(FriendlyName(device.Get()));
        ComPtr<IMMDevice> micDevice = m_micName.empty() ? nullptr : FindEndpoint(eCapture, m_micName.c_str());
        const std::string micFriendly = micDevice ? Narrow(FriendlyName(micDevice.Get())) : Narrow(m_micName);
        RC_LOGI("Microphone playback started on '%s' (mic='%s', %u Hz, %u ch, %u-bit%s, driftSmooth=%d)",
                feedFriendly.c_str(), micFriendly.c_str(), rate, channels, unsigned(fmt.bits),
                fmt.isFloat ? "f" : "", int(m_driftSmoothEnabled));
        m_available = true;
        // The microphone's recording level in Windows: RinCast's own driver reports the
        // control as hardware and never applies it, so on that route only we apply it here.
        // Steam's driver does apply it (measured on its capture path), and applying it a second
        // time gave 0.383 x 0.383 = 0.147 at the common 31% Windows setting - users had to push
        // the headset mic slider to its 300% ceiling to reach roughly half loudness.
        EndpointVolume level;
        const bool manualVolume = rc::ShouldApplyManualEndpointVolume(m_micSet) &&
                                  EnvFlagOr("RINCAST_MIC_ENDPOINT_VOLUME", true);
        level.Open(manualVolume && micDevice ? micDevice.Get() : nullptr);
        // Put the Windows recording volume of the virtual microphone on 0 dB once so it neither
        // attenuates nor (on non-linear capture scales) amplifies behind our back. Later changes
        // by the user still work normally on both routes.
        NormalizeCaptureVolumeToZeroDb(micDevice.Get());
        RC_LOGI("MicPlayer: Windows endpoint volume manual gain %s (micSet=%s)",
                manualVolume ? "on (driver leaves it to us)" : "off (driver/system applies it)", m_micSet.c_str());
        // Source samples are pulled from the jitter buffer in 10 ms blocks and
        // linearly resampled to the device rate; leftovers carry over.
        std::vector<int16_t> block(480);
        size_t blockPos = block.size();
        double pos = 0;
        int16_t prev = 0, cur = 0;
        const double step = double(rc::kAudioSampleRate) / rate;
        char hqMicEnv[8] = {};
        const bool useHqResample =
            (rate != rc::kAudioSampleRate) &&
            GetEnvironmentVariableA("RINCAST_AUDIO_HQ_RESAMPLE", hqMicEnv, sizeof(hqMicEnv)) > 0 &&
            hqMicEnv[0] == '1' && hqMicEnv[1] == '\0';
        rc::AudioResampler hqResampler;
        if (useHqResample) {
            hqResampler.Configure(rc::kAudioSampleRate, rate, 1);
        }
        int64_t lastMicDiagNs = rc::NowNs();
        // For the ten-second line: how loud the microphone feed was, and how much of it the soft
        // limiter below had to squeeze (its knee, 0.90, is the ceiling counted here).
        audio::LevelWindow levelWindow;
        while (m_running) {
            const DWORD waitRes = WaitForSingleObject(event, 200);
            if (waitRes == WAIT_FAILED) break;
            UINT32 padding = 0;
            if (FAILED(client->GetCurrentPadding(&padding))) break;
            if (waitRes != WAIT_OBJECT_0) continue;
            if (padding >= bufferFrames) continue;
            const UINT32 frames = bufferFrames - padding;
            BYTE* out = nullptr;
            if (FAILED(render->GetBuffer(frames, &out))) break;
            if (!out) {
                render->ReleaseBuffer(frames, AUDCLNT_BUFFERFLAGS_SILENT);
                continue;
            }
            level.Update();
            const bool metersOn = g_levelMetersEnabled.load(std::memory_order_relaxed);
            float meterPeak = 0.f;
            float windowPeak = 0.f;
            uint64_t windowLimited = 0;
            for (UINT32 i = 0; i < frames; i++) {
                float rawV = 0.f;
                if (useHqResample) {
                    const float sample = hqResampler.PullMono([&]() -> float {
                        if (blockPos >= block.size()) {
                            m_jitter.Pop(block.data(), int(block.size()));
                            blockPos = 0;
                        }
                        return float(block[blockPos++]) / 32768.f;
                    });
                    rawV = sample * level.Next();
                } else {
                    while (pos >= 1.0) {
                        if (blockPos >= block.size()) {
                            m_jitter.Pop(block.data(), int(block.size()));
                            blockPos = 0;
                        }
                        prev = cur;
                        cur = block[blockPos++];
                        pos -= 1.0;
                    }
                    rawV = (prev + (cur - prev) * float(pos)) / 32768.f * level.Next();
                    pos += step;
                }
                const float v = rc::SoftLimitSample(rawV, 0.90f);
                if (metersOn) meterPeak = std::max(meterPeak, std::fabs(v));
                windowPeak = std::max(windowPeak, std::fabs(v));
                windowLimited += uint64_t(std::fabs(rawV) > 0.90f);
                uint8_t* frame = out + size_t(i) * blockAlign;
                // GetBuffer hands back uninitialized memory: zero-fill any unsupported bit depth.
                std::memset(frame, 0, blockAlign);
                for (UINT c = 0; c < channels; c++) {
                    if (fmt.isFloat && fmt.bits == 32)
                        reinterpret_cast<float*>(frame)[c] = v;
                    else if (fmt.bits == 16)
                        reinterpret_cast<int16_t*>(frame)[c] = FloatToS16Clamped(v);
                    else if (fmt.bits == 24) {
                        const int32_t s24 = std::clamp(int32_t(std::lrint(double(v) * 8388607.0)), -8388608, 8388607);
                        uint8_t* p = frame + size_t(c) * 3;
                        p[0] = uint8_t(s24 & 0xFF);
                        p[1] = uint8_t((s24 >> 8) & 0xFF);
                        p[2] = uint8_t((s24 >> 16) & 0xFF);
                    } else if (fmt.bits == 32)
                        reinterpret_cast<int32_t*>(frame)[c] = int32_t(v * 2147483647.0);
                }
            }
            render->ReleaseBuffer(frames, 0);
            if (metersOn) g_micPeak.Push(meterPeak);
            levelWindow.Add(windowPeak, windowLimited);
            const int64_t micDiagNow = rc::NowNs();
            if (micDiagNow - lastMicDiagNs >= 10'000'000'000LL) {
                const int micBufMs = m_jitter.BufferedFrames() * 1000 / int(rc::kAudioSampleRate);
                const uint64_t redRec = m_redundancyRecovered.exchange(0, std::memory_order_relaxed);
                const uint64_t redPkts = m_redundancyPkts.exchange(0, std::memory_order_relaxed);
                const uint64_t underrunsNow = m_jitter.UnderrunCount();
                const uint64_t underruns =
                    underrunsNow >= m_lastUnderrunPrint ? underrunsNow - m_lastUnderrunPrint : 0;
                m_lastUnderrunPrint = underrunsNow;
                RC_LOGI("MicPlayer 10s: bufMs=%d targetMs=%d driftSmooth=%d red=%llu/%llu urun=%llu level=%s dBFS "
                        "limited=%llu",
                        micBufMs, m_jitter.TargetMs(), int(m_driftSmoothEnabled),
                        static_cast<unsigned long long>(redRec), static_cast<unsigned long long>(redPkts),
                        static_cast<unsigned long long>(underruns), levelWindow.PeakDbText().c_str(),
                        static_cast<unsigned long long>(levelWindow.AtCeiling()));
                levelWindow.Reset();
                lastMicDiagNs = micDiagNow;
            }
        }
        m_available = false;
        if (m_running) {
            RC_LOGW("Microphone endpoint invalidated/lost ('%s'); recovering", feedFriendly.c_str());
        }
        client->Stop();
        render.Reset();
        client.Reset();
        CloseHandle(event);
    }
    m_available = false;
    if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
}

}  // namespace rcs
