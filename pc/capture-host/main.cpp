// RinCast Capture Host (LocalSystem, active console session):
// Headless privileged helper with zero windows, zero tray, zero WebView2, zero HKCU,
// and zero ShellExecute.
//
// Modes:
//   --capture-host --pipe <random-name> --nonce <32-hex> --user-sid <S-1-5-...>
//       Creates a single-instance local-only Named Pipe restricted to SYSTEM,
//       Administrators, and the specific logged-in user SID; authenticates peer
//       image path + Authenticode (when self-signed/signed) + 128-bit nonce +
//       strictly monotonic sequence numbers, then executes SendInput on the active
//       input desktop (Default / Winlogon / UAC).
//   --probe-desktop
//       Diagnostic probe: switches to active input desktop, creates D3D11 device +
//       IDXGIOutput1::DuplicateOutput, and prints HRESULT / DeviceName / UOI_NAME /
//       first AcquireNextFrame result.
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <sddl.h>
#include <softpub.h>
#include <wintrust.h>
#include <wrl/client.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "capture/desktop_capture.h"
#include "capture_video_ipc.h"
#include "gpu.h"
#include "input_pipe_server.h"
#include "vr_bridge.h"

namespace {

using Microsoft::WRL::ComPtr;
using namespace rcs::capture_host;

constexpr const wchar_t* kStopEventName = L"Global\\RinCast.Capture.Stop";

std::atomic<bool> g_stop{false};

std::filesystem::path ExeDir() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(buf).parent_path();
}

std::wstring DesktopName(HDESK desk) {
    if (!desk) return {};
    wchar_t name[256]{};
    DWORD needed = 0;
    if (!GetUserObjectInformationW(desk, UOI_NAME, name, sizeof(name), &needed)) return {};
    return name;
}

bool SwitchThreadToInputDesktop(std::wstring* outName = nullptr) {
    HDESK inputDesk = OpenInputDesktop(0, FALSE,
                                       DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS |
                                           DESKTOP_CREATEWINDOW | DESKTOP_SWITCHDESKTOP |
                                           GENERIC_READ | GENERIC_WRITE);
    if (!inputDesk) {
        inputDesk = OpenInputDesktop(0, FALSE, MAXIMUM_ALLOWED);
        if (!inputDesk) return false;
    }
    const std::wstring target = DesktopName(inputDesk);
    if (outName) *outName = target;
    const std::wstring current = DesktopName(GetThreadDesktop(GetCurrentThreadId()));
    bool ok = true;
    if (target.empty() || _wcsicmp(target.c_str(), current.c_str()) != 0) {
        ok = SetThreadDesktop(inputDesk) != FALSE;
        if (!ok) {
            static std::atomic<ULONGLONG> lastWarnMs{0};
            const ULONGLONG nowMs = GetTickCount64();
            ULONGLONG prev = lastWarnMs.load(std::memory_order_relaxed);
            if (nowMs - prev >= 5000 && lastWarnMs.compare_exchange_strong(prev, nowMs, std::memory_order_relaxed)) {
                fwprintf(stderr, L"[WARN] CaptureHost: SetThreadDesktop(%ls -> %ls) failed (err=%lu)\n",
                         current.c_str(), target.c_str(), GetLastError());
            }
        }
    }
    CloseDesktop(inputDesk);
    return ok;
}

// Ownership marker for the temporary SoftwareSASGeneration relaxation in TriggerSoftwareSas.
//
// capture-host runs inside a KILL_ON_JOB_CLOSE job and the service hard-kills it on its stop path,
// so a kill landing between "policy relaxed" and "policy restored" left bit 0 set machine-wide for
// good: from then on any service-context process could generate a software SAS, and the weakening
// survived uninstall. The marker records that RinCast owns bit 0 right now; the next capture-host
// start (SelfHealSoftwareSasPolicy) and uninstall.ps1 use it to put the bit back.
//
// Existence-only on purpose: no previous value is read back out of the marker, so even a forged
// marker can only make us *clear* bit 0 (the hardening direction), never set one. It lives under
// the service's own SCM key, where standard users get read access only and so cannot create the
// value. When that key is absent (service not installed, e.g. a manual --probe-desktop run) the
// marker is skipped and nothing else changes.
constexpr const wchar_t* kServiceKeyPath = L"SYSTEM\\CurrentControlSet\\Services\\RinCastService";
constexpr const wchar_t* kSasMarkerSubKey = L"Parameters";
constexpr const wchar_t* kSasMarkerValue = L"SasPolicyOwned";
constexpr const wchar_t* kSasPolicyPath = L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Policies\\System";
constexpr const wchar_t* kSasPolicyValue = L"SoftwareSASGeneration";
// KEY_WOW64_64KEY keeps both keys in the 64-bit view whatever bitness this is built as: a redirect
// into Wow6432Node would put the policy where SendSAS does not look, and silently do nothing.
constexpr REGSAM kReg64View = KEY_WOW64_64KEY;

// Opens the service's own Parameters subkey. BUILTIN\Users get ReadKey (verified) on
// HKLM\SYSTEM\CurrentControlSet\Services\<svc>, so a standard user can neither create the
// subkey nor write the value: the marker cannot be forged. Returns nullptr when the service is not
// installed - a manual --probe-desktop run must not leave a stray Services\RinCastService behind.
HKEY OpenSasMarkerKey(bool create) {
    HKEY svcKey = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kServiceKeyPath, 0, KEY_QUERY_VALUE | kReg64View, &svcKey) !=
        ERROR_SUCCESS) {
        return nullptr;
    }
    HKEY key = nullptr;
    // Open-only on the read path: RegCreateKeyExW would leave a stray empty Parameters subkey
    // behind on every start, and the marker is only ever created by the write path.
    const LONG status = create
                            ? RegCreateKeyExW(svcKey, kSasMarkerSubKey, 0, nullptr, 0,
                                              KEY_QUERY_VALUE | KEY_SET_VALUE | kReg64View, nullptr, &key, nullptr)
                            : RegOpenKeyExW(svcKey, kSasMarkerSubKey, 0, KEY_QUERY_VALUE | kReg64View, &key);
    RegCloseKey(svcKey);
    return status == ERROR_SUCCESS ? key : nullptr;
}

bool SetSasPolicyMarker(bool owned) {
    HKEY key = OpenSasMarkerKey(true);
    if (!key) return false;  // service not installed, or the key is not writable; carry on unmarked
    bool ok = false;
    if (owned) {
        const DWORD one = 1;
        ok = RegSetValueExW(key, kSasMarkerValue, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&one), sizeof(one)) ==
             ERROR_SUCCESS;
    } else {
        const LONG removed = RegDeleteValueW(key, kSasMarkerValue);
        ok = removed == ERROR_SUCCESS || removed == ERROR_FILE_NOT_FOUND;
    }
    RegCloseKey(key);
    return ok;
}

// Clears bit 0 of SoftwareSASGeneration if a previous capture-host died while it owned the bit.
// Only ever clears, and only when our own marker says the bit is ours.
void SelfHealSoftwareSasPolicy() {
    HKEY markerKey = OpenSasMarkerKey(false);
    if (!markerKey) return;
    DWORD owned = 0;
    DWORD type = 0;
    DWORD size = sizeof(owned);
    const bool marked = RegQueryValueExW(markerKey, kSasMarkerValue, nullptr, &type,
                                         reinterpret_cast<LPBYTE>(&owned), &size) == ERROR_SUCCESS &&
                        type == REG_DWORD && owned != 0;
    RegCloseKey(markerKey);
    if (!marked) return;

    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kSasPolicyPath, 0, KEY_QUERY_VALUE | KEY_SET_VALUE | kReg64View, &key) ==
        ERROR_SUCCESS) {
        DWORD value = 0;
        type = 0;
        size = sizeof(value);
        if (RegQueryValueExW(key, kSasPolicyValue, nullptr, &type, reinterpret_cast<LPBYTE>(&value), &size) ==
                ERROR_SUCCESS &&
            type == REG_DWORD && (value & 1u) != 0) {
            const DWORD restored = value & ~1u;
            // 0 is the Windows default and the value is normally absent, so drop it rather than
            // leave a 0 behind for Group Policy to fight over.
            const LONG status = restored == 0
                                    ? RegDeleteValueW(key, kSasPolicyValue)
                                    : RegSetValueExW(key, kSasPolicyValue, 0, REG_DWORD,
                                                     reinterpret_cast<const BYTE*>(&restored), sizeof(restored));
            fwprintf(stderr,
                     L"[WARN] CaptureHost: a previous run was killed while %ls was relaxed; restored %lu -> %lu "
                     L"(status=%ld)\n",
                     kSasPolicyValue, value, restored, status);
        }
        RegCloseKey(key);
    }
    SetSasPolicyMarker(false);
}

// Returns true only when Ctrl+Alt+Del really was delivered to winlogon.
//
// SendSAS(FALSE) is a documented no-op unless SoftwareSASGeneration allows the calling context, so
// "we called it" is not "the user saw Ctrl+Alt+Del". The reply travels back over the input pipe and
// the Streamer logs it as success or failure, so it has to reflect the policy state: either the
// policy already allowed services, or our own write landed.
bool TriggerSoftwareSas() {
    using SendSasFn = VOID(WINAPI*)(BOOL);
    HMODULE sasMod = LoadLibraryExW(L"sas.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!sasMod) {
        fwprintf(stderr, L"[WARN] CaptureHost: failed to load sas.dll (err=%lu)\n", GetLastError());
        return false;
    }
    auto fn = reinterpret_cast<SendSasFn>(GetProcAddress(sasMod, "SendSAS"));
    if (!fn) {
        fwprintf(stderr, L"[WARN] CaptureHost: SendSAS export not found in sas.dll\n");
        FreeLibrary(sasMod);
        return false;
    }

    HKEY key = nullptr;
    bool hadValue = false;
    bool modified = false;
    bool markerSet = false;
    DWORD oldValue = 0;
    if (RegCreateKeyExW(HKEY_LOCAL_MACHINE, kSasPolicyPath, 0, nullptr, 0,
                        KEY_QUERY_VALUE | KEY_SET_VALUE | kReg64View, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        // Read-only fallback: a Group Policy-locked key cannot be written, but it may already allow
        // services. Guessing in either direction would make the reply the Streamer logs a lie.
        if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, kSasPolicyPath, 0, KEY_QUERY_VALUE | kReg64View, &key) !=
            ERROR_SUCCESS) {
            fwprintf(stderr,
                     L"[WARN] CaptureHost: cannot read the %ls policy (err=%lu); reporting Ctrl+Alt+Del as failed\n",
                     kSasPolicyValue, GetLastError());
            key = nullptr;
        }
    }
    if (key) {
        DWORD type = 0;
        DWORD size = sizeof(oldValue);
        if (RegQueryValueExW(key, kSasPolicyValue, nullptr, &type, reinterpret_cast<LPBYTE>(&oldValue), &size) ==
                ERROR_SUCCESS &&
            type == REG_DWORD) {
            hadValue = true;
        }
    }
    const bool alreadyAllowed = hadValue && (oldValue & 1u) != 0;
    if (key && !alreadyAllowed) {
        const DWORD newValue = hadValue ? (oldValue | 1u) : 1u;
        // Marker before the write: from this instant a hard kill leaves something that can undo us.
        markerSet = SetSasPolicyMarker(true);
        modified = RegSetValueExW(key, kSasPolicyValue, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&newValue),
                                  sizeof(newValue)) == ERROR_SUCCESS;
    }
    const bool policyAllows = alreadyAllowed || modified;
    if (!policyAllows) {
        fwprintf(stderr, L"[WARN] CaptureHost: %ls could not be enabled; SendSAS will be a no-op\n",
                 kSasPolicyValue);
    }
    fn(FALSE);
    if (key) {
        if (modified) {
            if (hadValue) {
                RegSetValueExW(key, kSasPolicyValue, 0, REG_DWORD, reinterpret_cast<const BYTE*>(&oldValue),
                               sizeof(oldValue));
            } else {
                RegDeleteValueW(key, kSasPolicyValue);
            }
        }
        RegCloseKey(key);
    }
    if (markerSet) SetSasPolicyMarker(false);
    FreeLibrary(sasMod);
    return policyAllows;
}

// Declared by capture-host.manifest (PerMonitorV2), which is what actually makes this process
// DPI-aware before its first line runs. The call below is the belt-and-braces path, and it is
// resolved at run time on purpose: SetProcessDpiAwarenessContext is a user32 export that only
// exists from Windows 10 1703 on, so a static import would stop the loader from starting this
// SYSTEM process at all on older builds - and the service would then re-launch it every <=15s
// forever with nothing but an OutputDebugString to show for it.
void EnablePerMonitorV2DpiAwareness() {
    using SetDpiCtxFn = BOOL(WINAPI*)(DPI_AWARENESS_CONTEXT);
    HMODULE user32 = GetModuleHandleW(L"user32.dll");
    if (!user32) user32 = LoadLibraryExW(L"user32.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!user32) {
        fwprintf(stderr, L"[WARN] CaptureHost: user32.dll unavailable; running DPI-unaware\n");
        return;
    }
    const auto fn = reinterpret_cast<SetDpiCtxFn>(GetProcAddress(user32, "SetProcessDpiAwarenessContext"));
    if (!fn) {
        fwprintf(stderr,
                 L"[WARN] CaptureHost: SetProcessDpiAwarenessContext is not exported (pre-1703); relying on the "
                 L"embedded manifest\n");
        return;
    }
    SetLastError(ERROR_SUCCESS);
    if (!fn(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        // ERROR_ACCESS_DENIED is the expected answer when the manifest already set the awareness.
        // Anything else means GetCursorPos would hand the Streamer virtualised coordinates, and the
        // headset cursor would drift on a display scaled above 100%.
        const DWORD err = GetLastError();
        if (err != ERROR_ACCESS_DENIED) {
            fwprintf(stderr,
                     L"[WARN] CaptureHost: SetProcessDpiAwarenessContext failed (err=%lu); cursor coordinates may "
                     L"not match the Streamer\n",
                     err);
        }
    }
}

int ProbeDesktop() {
    std::wstring deskName;
    const bool switched = SwitchThreadToInputDesktop(&deskName);
    wprintf(L"SwitchThreadToInputDesktop=%d UOI_NAME=%ls\n", int(switched), deskName.c_str());
    fflush(stdout);

    ComPtr<IDXGIFactory4> factory;
    HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
    wprintf(L"CreateDXGIFactory1 hr=0x%08lX\n", static_cast<unsigned long>(hr));
    fflush(stdout);
    if (FAILED(hr) || !factory) return 1;

    bool anyOutput = false;
    bool anyOk = false;
    for (UINT ai = 0;; ++ai) {
        ComPtr<IDXGIAdapter1> adapter;
        if (factory->EnumAdapters1(ai, &adapter) == DXGI_ERROR_NOT_FOUND) break;
        if (!adapter) continue;
        DXGI_ADAPTER_DESC1 ad{};
        adapter->GetDesc1(&ad);
        wprintf(L"Adapter[%u] LUID=0x%08lX:%08lX Flags=0x%X Desc=%ls\n", ai,
                static_cast<unsigned long>(ad.AdapterLuid.HighPart),
                static_cast<unsigned long>(ad.AdapterLuid.LowPart), ad.Flags, ad.Description);
        fflush(stdout);
        if (ad.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) continue;

        for (UINT oi = 0;; ++oi) {
            ComPtr<IDXGIOutput> output;
            if (adapter->EnumOutputs(oi, &output) == DXGI_ERROR_NOT_FOUND) break;
            if (!output) continue;
            anyOutput = true;

            std::wstring curDesk;
            const bool sw = SwitchThreadToInputDesktop(&curDesk);
            DXGI_OUTPUT_DESC od{};
            output->GetDesc(&od);

            ComPtr<ID3D11Device> dev;
            ComPtr<ID3D11DeviceContext> ctx;
            D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
            hr = D3D11CreateDevice(adapter.Get(), D3D_DRIVER_TYPE_UNKNOWN, nullptr,
                                   D3D11_CREATE_DEVICE_BGRA_SUPPORT, nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
            wprintf(L"  Output[%u] DeviceName=%ls Switch=%d UOI_NAME=%ls D3D11CreateDevice hr=0x%08lX\n", oi,
                    od.DeviceName, int(sw), curDesk.c_str(), static_cast<unsigned long>(hr));
            fflush(stdout);
            if (FAILED(hr) || !dev) continue;

            ComPtr<IDXGIOutput1> output1;
            if (FAILED(output.As(&output1)) || !output1) {
                wprintf(L"    IDXGIOutput1 QI failed\n");
                fflush(stdout);
                continue;
            }

            ComPtr<IDXGIOutputDuplication> dup;
            hr = output1->DuplicateOutput(dev.Get(), &dup);
            wprintf(L"    DuplicateOutput hr=0x%08lX\n", static_cast<unsigned long>(hr));
            fflush(stdout);
            if (FAILED(hr) || !dup) continue;

            DXGI_OUTDUPL_FRAME_INFO info{};
            ComPtr<IDXGIResource> res;
            hr = dup->AcquireNextFrame(500, &info, &res);
            wprintf(L"    AcquireNextFrame hr=0x%08lX LastPresentTime=%lld\n", static_cast<unsigned long>(hr),
                    static_cast<long long>(info.LastPresentTime.QuadPart));
            fflush(stdout);
            if (SUCCEEDED(hr)) dup->ReleaseFrame();
            if (SUCCEEDED(hr) || hr == DXGI_ERROR_WAIT_TIMEOUT) anyOk = true;
        }
    }
    if (!anyOutput) {
        wprintf(L"No DXGI outputs enumerated.\n");
        fflush(stdout);
    }
    return anyOk ? 0 : 1;
}

struct VideoWorker {
    HANDLE pipe = INVALID_HANDLE_VALUE;
    std::atomic<bool> done{false};
    std::thread thread;
};

std::mutex g_videoWorkersMutex;
std::vector<std::unique_ptr<VideoWorker>> g_videoWorkers;

void ReapFinishedVideoWorkers() {
    std::vector<std::unique_ptr<VideoWorker>> finished;
    {
        std::lock_guard lock(g_videoWorkersMutex);
        auto it = g_videoWorkers.begin();
        while (it != g_videoWorkers.end()) {
            if ((*it)->done.load(std::memory_order_acquire)) {
                finished.push_back(std::move(*it));
                it = g_videoWorkers.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& w : finished) {
        if (w->thread.joinable()) w->thread.join();
    }
}

void HandleVideoClient(HANDLE pipe, ULONG clientPid, VideoWorker* self) {
    struct Guard {
        HANDLE pipe;
        VideoWorker* self;
        ~Guard() {
            {
                std::lock_guard lock(g_videoWorkersMutex);
                self->pipe = INVALID_HANDLE_VALUE;
            }
            if (!g_stop.load(std::memory_order_acquire)) FlushFileBuffers(pipe);
            DisconnectNamedPipe(pipe);
            CloseHandle(pipe);
            self->done.store(true, std::memory_order_release);
        }
    } guard{pipe, self};

    rcs::ScopedCoInit com;
    rcs::ipc::VideoInitReq initReq{};
    if (!ReadExact(pipe, &initReq, sizeof(initReq)) || initReq.magic != rcs::ipc::kVideoIpcMagic ||
        initReq.op != rcs::ipc::kOpVideoInit) {
        return;
    }

    auto sendInitFail = [&] {
        rcs::ipc::VideoInitReply fail{};
        WriteExact(pipe, &fail, sizeof(fail));
    };

    const UINT evenW = initReq.outWidth & ~1u;
    const UINT evenH = initReq.outHeight & ~1u;
    if (evenW < 2 || evenW > 8192 || evenH < 2 || evenH > 8192 || initReq.monitorWidth <= 0 ||
        initReq.monitorHeight <= 0) {
        sendInitFail();
        return;
    }

    rcs::MonitorInfo mon{};
    initReq.monitorId[sizeof(initReq.monitorId) - 1] = '\0';
    mon.id = initReq.monitorId;
    mon.adapterLuid.HighPart = initReq.adapterLuidHigh;
    mon.adapterLuid.LowPart = initReq.adapterLuidLow;
    mon.width = initReq.monitorWidth;
    mon.height = initReq.monitorHeight;
    mon.rotation = initReq.rotation;

    SwitchThreadToInputDesktop();
    auto adapter = rcs::AdapterByLuid(mon.adapterLuid);
    if (!adapter) {
        sendInitFail();
        return;
    }
    ComPtr<ID3D11DeviceContext> ctx;
    auto device = rcs::CreateDevice(adapter.Get(), &ctx);
    if (!device || !ctx) {
        sendInitFail();
        return;
    }

    rcs::DesktopCapture capture;
    if (!capture.Init(device.Get(), mon, evenW, evenH)) {
        sendInitFail();
        return;
    }

    D3D11_TEXTURE2D_DESC td{};
    td.Width = evenW;
    td.Height = evenH;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

    ComPtr<ID3D11Texture2D> slotTex[rcs::ipc::kVideoRingSlots];
    ComPtr<IDXGIKeyedMutex> slotMutex[rcs::ipc::kVideoRingSlots];
    HANDLE clientProc = OpenProcess(PROCESS_DUP_HANDLE, FALSE, clientPid);
    if (!clientProc) {
        sendInitFail();
        return;
    }

    rcs::ipc::VideoInitReply initReply{};
    HANDLE dupedPeer[rcs::ipc::kVideoRingSlots]{};
    bool ringOk = true;
    for (uint32_t i = 0; i < rcs::ipc::kVideoRingSlots; ++i) {
        if (FAILED(device->CreateTexture2D(&td, nullptr, &slotTex[i])) || !slotTex[i] ||
            FAILED(slotTex[i].As(&slotMutex[i])) || !slotMutex[i]) {
            ringOk = false;
            break;
        }
        ComPtr<IDXGIResource1> res1;
        if (FAILED(slotTex[i].As(&res1)) || !res1) {
            ringOk = false;
            break;
        }
        HANDLE localHandle = nullptr;
        if (FAILED(res1->CreateSharedHandle(nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr,
                                            &localHandle)) ||
            !localHandle) {
            ringOk = false;
            break;
        }
        HANDLE peerHandle = nullptr;
        const BOOL dupOk = DuplicateHandle(GetCurrentProcess(), localHandle, clientProc, &peerHandle, 0, FALSE,
                                           DUPLICATE_SAME_ACCESS);
        CloseHandle(localHandle);
        if (!dupOk || !peerHandle) {
            ringOk = false;
            break;
        }
        dupedPeer[i] = peerHandle;
        initReply.peerHandles[i] = static_cast<uint64_t>(reinterpret_cast<uintptr_t>(peerHandle));
    }

    auto closeDupedPeerHandles = [&] {
        for (uint32_t i = 0; i < rcs::ipc::kVideoRingSlots; ++i) {
            if (dupedPeer[i]) {
                DuplicateHandle(clientProc, dupedPeer[i], nullptr, nullptr, 0, FALSE, DUPLICATE_CLOSE_SOURCE);
                dupedPeer[i] = nullptr;
            }
        }
    };

    if (!ringOk) {
        closeDupedPeerHandles();
        CloseHandle(clientProc);
        sendInitFail();
        return;
    }

    initReply.ok = 1;
    if (!WriteExact(pipe, &initReply, sizeof(initReply))) {
        closeDupedPeerHandles();
        CloseHandle(clientProc);
        capture.Shutdown();
        return;
    }
    CloseHandle(clientProc);

    int lastSlot = 1;
    while (!g_stop.load(std::memory_order_relaxed)) {
        rcs::ipc::VideoCaptureReq req{};
        if (!ReadExact(pipe, &req, sizeof(req))) break;
        if (req.magic != rcs::ipc::kVideoIpcMagic || req.op != rcs::ipc::kOpVideoCapture) break;

        const UINT waitMs = std::min<uint32_t>(req.timeoutMs, 250u);
        const auto res = capture.Capture(waitMs);

        rcs::ipc::VideoCaptureReply reply{};
        reply.slot = -1;
        reply.hasDesktop = capture.HasDesktop() ? 1u : 0u;
        const POINT cp = capture.CursorPosition();
        reply.cursorX = cp.x;
        reply.cursorY = cp.y;

        if (res == rcs::DesktopCapture::Result::NewFrame) {
            const int nextSlot = (lastSlot + 1) & 1;
            HRESULT acqHr = S_OK;
            const rcvr::KeyedAcquire acquired =
                rcvr::ClassifyAcquire(slotMutex[nextSlot]->AcquireSync(0, rcs::ipc::kKeyedMutexTimeoutMs), &acqHr);
            if (acquired == rcvr::KeyedAcquire::Abandoned) {
                slotMutex[nextSlot]->ReleaseSync(1);
            }
            if (acquired == rcvr::KeyedAcquire::Acquired) {
                ctx->CopyResource(slotTex[nextSlot].Get(), capture.Output());
                ctx->Flush();
                slotMutex[nextSlot]->ReleaseSync(1);
                lastSlot = nextSlot;
                reply.result = rcs::ipc::kCapResultNewFrame;
                reply.slot = nextSlot;
                reply.hasDesktop = 1u;
            } else {
                reply.result = rcs::ipc::kCapResultLost;
                if (!g_stop.load(std::memory_order_acquire)) {
                    WriteExact(pipe, &reply, sizeof(reply));
                }
                break;
            }
            (void)acqHr;
        } else if (res == rcs::DesktopCapture::Result::NoChange) {
            reply.result = rcs::ipc::kCapResultNoChange;
        } else if (res == rcs::DesktopCapture::Result::Lost) {
            reply.result = rcs::ipc::kCapResultLost;
        } else {
            reply.result = rcs::ipc::kCapResultError;
        }

        if (g_stop.load(std::memory_order_acquire)) break;
        if (!WriteExact(pipe, &reply, sizeof(reply))) break;
        if (res == rcs::DesktopCapture::Result::Error) break;
    }

    capture.Shutdown();
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    // r34 RI-08: restrict DLL search to app dir + System32 before any further load.
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    EnablePerMonitorV2DpiAwareness();
    // Undo a SoftwareSASGeneration bit an earlier run was killed while holding, before we do
    // anything else that could be killed too.
    SelfHealSoftwareSasPolicy();
    std::wstring pipeShortName;
    std::wstring nonceHex;
    std::wstring userSid;
    for (int i = 1; i < argc; ++i) {
        if (_wcsicmp(argv[i], L"--probe-desktop") == 0) return ProbeDesktop();
        if (_wcsicmp(argv[i], L"--pipe") == 0 && i + 1 < argc) pipeShortName = argv[++i];
        else if (_wcsicmp(argv[i], L"--nonce") == 0 && i + 1 < argc) nonceHex = argv[++i];
        else if (_wcsicmp(argv[i], L"--user-sid") == 0 && i + 1 < argc) userSid = argv[++i];
    }

    uint8_t expectedNonce[16]{};
    if (pipeShortName.empty() || !ParseHex16(nonceHex, expectedNonce) || !IsValidSidString(userSid)) {
        fwprintf(stderr, L"[ERROR] CaptureHost: missing or invalid --pipe / --nonce / --user-sid\n");
        return 2;
    }

    const std::wstring fullPipeName = L"\\\\.\\pipe\\" + pipeShortName;
    const std::wstring videoPipeName = fullPipeName + L".video";
    const std::filesystem::path expectedStreamer = ExeDir() / L"RinCast Streamer.exe";
    wchar_t selfBuf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, selfBuf, MAX_PATH);
    const bool requireSignature = VerifyAuthenticode(selfBuf);

    HANDLE pipe = CreateRestrictedPipe(fullPipeName, userSid, 1, true);
    if (pipe == INVALID_HANDLE_VALUE) {
        fwprintf(stderr, L"[ERROR] CaptureHost: CreateNamedPipeW failed (err=%lu)\n", GetLastError());
        return 1;
    }

    std::thread videoAcceptThread([videoPipeName, userSid, expectedStreamer, requireSignature, expectedNonce] {
        constexpr DWORD kMaxVideoInstances = 8;
        bool firstVideoInstance = true;
        while (!g_stop.load(std::memory_order_relaxed)) {
            ReapFinishedVideoWorkers();
            HANDLE vpipe = CreateRestrictedPipe(videoPipeName, userSid, kMaxVideoInstances, firstVideoInstance);
            if (vpipe == INVALID_HANDLE_VALUE) {
                if (firstVideoInstance && GetLastError() == ERROR_ACCESS_DENIED) {
                    fwprintf(stderr, L"[ERROR] CaptureHost: video pipe name already squatted\n");
                    break;
                }
                Sleep(200);
                continue;
            }
            firstVideoInstance = false;
            const BOOL connected = ConnectNamedPipe(vpipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED;
            if (!connected || g_stop.load(std::memory_order_relaxed)) {
                DisconnectNamedPipe(vpipe);
                CloseHandle(vpipe);
                continue;
            }

            ULONG clientPid = 0;
            if (!VerifyPeerProcess(vpipe, expectedStreamer, requireSignature, &clientPid)) {
                DisconnectNamedPipe(vpipe);
                CloseHandle(vpipe);
                continue;
            }
            if (g_stop.load(std::memory_order_acquire)) {
                DisconnectNamedPipe(vpipe);
                CloseHandle(vpipe);
                break;
            }

            rcs::ipc::VideoAuthReq authReq{};
            if (!ReadExact(vpipe, &authReq, sizeof(authReq)) || authReq.magic != rcs::ipc::kVideoIpcMagic ||
                authReq.op != rcs::ipc::kOpVideoAuth || !ConstantTimeEqual16(authReq.nonce, expectedNonce)) {
                fwprintf(stderr, L"[WARN] CaptureHost: video client failed nonce handshake\n");
                DisconnectNamedPipe(vpipe);
                CloseHandle(vpipe);
                continue;
            }
            const rcs::ipc::VideoAuthReply authOk{1};
            if (!WriteExact(vpipe, &authOk, sizeof(authOk))) {
                DisconnectNamedPipe(vpipe);
                CloseHandle(vpipe);
                continue;
            }

            auto worker = std::make_unique<VideoWorker>();
            worker->pipe = vpipe;
            VideoWorker* raw = worker.get();
            worker->thread = std::thread([vpipe, clientPid, raw] { HandleVideoClient(vpipe, clientPid, raw); });
            {
                std::lock_guard lock(g_videoWorkersMutex);
                if (g_stop.load(std::memory_order_acquire)) {
                    if (worker->pipe != INVALID_HANDLE_VALUE) CancelIoEx(worker->pipe, nullptr);
                    if (worker->thread.joinable()) {
                        CancelSynchronousIo(reinterpret_cast<HANDLE>(worker->thread.native_handle()));
                    }
                }
                g_videoWorkers.push_back(std::move(worker));
            }
        }
    });

    HANDLE videoAcceptHandle = reinterpret_cast<HANDLE>(videoAcceptThread.native_handle());
    std::thread stopWatcher([fullPipeName, videoPipeName, pipe, videoAcceptHandle] {
        HANDLE ev = OpenEventW(SYNCHRONIZE, FALSE, kStopEventName);
        if (!ev) return;
        WaitForSingleObject(ev, INFINITE);
        CloseHandle(ev);
        g_stop.store(true, std::memory_order_release);
        for (int attempt = 0; attempt < 5; ++attempt) {
            CancelIoEx(pipe, nullptr);
            if (videoAcceptHandle) CancelSynchronousIo(videoAcceptHandle);
            HANDLE wakeIn = CreateFileW(fullPipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                        SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
            if (wakeIn != INVALID_HANDLE_VALUE) CloseHandle(wakeIn);
            HANDLE wakeVid = CreateFileW(videoPipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                                         SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
            if (wakeVid != INVALID_HANDLE_VALUE) CloseHandle(wakeVid);
            {
                std::lock_guard lock(g_videoWorkersMutex);
                for (auto& w : g_videoWorkers) {
                    if (w->pipe != INVALID_HANDLE_VALUE) CancelIoEx(w->pipe, nullptr);
                    if (w->thread.joinable()) {
                        CancelSynchronousIo(reinterpret_cast<HANDLE>(w->thread.native_handle()));
                    }
                }
            }
            Sleep(50);
        }
    });

    InputPipeServerHooks inputHooks;
    inputHooks.verifyPeer = [](HANDLE h, const std::filesystem::path& exe, bool sig, ULONG* pid) {
        return VerifyPeerProcess(h, exe, sig, pid);
    };
    inputHooks.switchDesktop = [] { return SwitchThreadToInputDesktop(); };
    inputHooks.sendInput = [](UINT count, const INPUT* inputs, int cbSize) {
        return UINT(SendInput(count, const_cast<INPUT*>(inputs), cbSize));
    };
    inputHooks.sendSas = [] { return TriggerSoftwareSas(); };
    RunInputPipeServer(pipe, expectedStreamer, requireSignature, expectedNonce, g_stop, inputHooks);

    // Join stopWatcher before closing pipe or joining threads whose handles stopWatcher may cancel.
    if (stopWatcher.joinable()) stopWatcher.join();
    CloseHandle(pipe);
    if (videoAcceptThread.joinable()) videoAcceptThread.join();
    {
        std::vector<std::unique_ptr<VideoWorker>> remaining;
        {
            std::lock_guard lock(g_videoWorkersMutex);
            remaining.swap(g_videoWorkers);
        }
        for (auto& w : remaining) {
            if (w->thread.joinable()) w->thread.join();
        }
    }
    return 0;
}
