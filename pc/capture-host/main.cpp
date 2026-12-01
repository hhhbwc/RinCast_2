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
#include <dxgi1_2.h>
#include <sddl.h>
#include <softpub.h>
#include <wintrust.h>
#include <wrl/client.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>
#include <thread>
#include <vector>

namespace {

using Microsoft::WRL::ComPtr;

constexpr const wchar_t* kStopEventName = L"Global\\RinCast.Capture.Stop";
constexpr uint32_t kIpcMagic = 0x52434348u;  // "RCCH"
constexpr uint32_t kOpSendInput = 1;
constexpr uint32_t kOpAuth = 2;
constexpr uint32_t kMaxInputsPerBatch = 64;

#pragma pack(push, 1)
struct IpcHandshake {
    uint32_t magic;
    uint32_t op;
    uint8_t nonce[16];
};

struct IpcInputHeader {
    uint32_t magic;
    uint32_t op;
    uint64_t seq;
    uint32_t count;
};
#pragma pack(pop)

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
    if (target.empty() || target != current) {
        ok = SetThreadDesktop(inputDesk) != FALSE;
    }
    CloseDesktop(inputDesk);
    return ok;
}

bool ParseHex16(const std::wstring& hex, uint8_t out[16]) {
    if (hex.size() != 32) return false;
    auto val = [](wchar_t c) -> int {
        if (c >= L'0' && c <= L'9') return c - L'0';
        if (c >= L'a' && c <= L'f') return 10 + (c - L'a');
        if (c >= L'A' && c <= L'F') return 10 + (c - L'A');
        return -1;
    };
    for (int i = 0; i < 16; ++i) {
        const int hi = val(hex[i * 2]);
        const int lo = val(hex[i * 2 + 1]);
        if (hi < 0 || lo < 0) return false;
        out[i] = uint8_t((hi << 4) | lo);
    }
    return true;
}

bool IsValidSidString(const std::wstring& s) {
    if (s.size() < 4 || s.rfind(L"S-1-", 0) != 0) return false;
    PSID sid = nullptr;
    if (!ConvertStringSidToSidW(s.c_str(), &sid)) return false;
    LocalFree(sid);
    return true;
}

bool ConstantTimeEqual16(const uint8_t a[16], const uint8_t b[16]) {
    uint8_t diff = 0;
    for (int i = 0; i < 16; ++i) diff |= uint8_t(a[i] ^ b[i]);
    return diff == 0;
}

bool VerifyAuthenticode(const std::wstring& path) {
    WINTRUST_FILE_INFO fileInfo{};
    fileInfo.cbStruct = sizeof(fileInfo);
    fileInfo.pcwszFilePath = path.c_str();
    GUID action = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    WINTRUST_DATA data{};
    data.cbStruct = sizeof(data);
    data.dwUIChoice = WTD_UI_NONE;
    data.fdwRevocationChecks = WTD_REVOKE_NONE;
    data.dwUnionChoice = WTD_CHOICE_FILE;
    data.pFile = &fileInfo;
    data.dwStateAction = WTD_STATEACTION_VERIFY;
    data.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
    const LONG st = WinVerifyTrust(nullptr, &action, &data);
    data.dwStateAction = WTD_STATEACTION_CLOSE;
    WinVerifyTrust(nullptr, &action, &data);
    return st == ERROR_SUCCESS;
}

bool VerifyPeerProcess(HANDLE pipe, const std::filesystem::path& expectedExe, bool requireSignature) {
    ULONG clientPid = 0;
    if (!GetNamedPipeClientProcessId(pipe, &clientPid) || clientPid == 0) {
        fwprintf(stderr, L"[WARN] CaptureHost: GetNamedPipeClientProcessId failed (err=%lu)\n", GetLastError());
        return false;
    }
    HANDLE proc = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, clientPid);
    if (!proc) {
        fwprintf(stderr, L"[WARN] CaptureHost: OpenProcess(%lu) failed (err=%lu)\n", clientPid, GetLastError());
        return false;
    }
    wchar_t imgBuf[MAX_PATH * 2]{};
    DWORD imgLen = DWORD(std::size(imgBuf));
    const BOOL ok = QueryFullProcessImageNameW(proc, 0, imgBuf, &imgLen);
    CloseHandle(proc);
    if (!ok) {
        fwprintf(stderr, L"[WARN] CaptureHost: QueryFullProcessImageNameW(%lu) failed (err=%lu)\n", clientPid,
                 GetLastError());
        return false;
    }
    std::error_code ec;
    const std::filesystem::path actual = std::filesystem::weakly_canonical(imgBuf, ec);
    const std::filesystem::path expected = std::filesystem::weakly_canonical(expectedExe, ec);
    if (_wcsicmp(actual.c_str(), expected.c_str()) != 0) {
        fwprintf(stderr, L"[WARN] CaptureHost: rejected unexpected client pid=%lu image=%ls\n", clientPid,
                 actual.c_str());
        return false;
    }
    if (requireSignature && !VerifyAuthenticode(actual.wstring())) {
        fwprintf(stderr, L"[WARN] CaptureHost: rejected unsigned/untrusted client pid=%lu image=%ls\n", clientPid,
                 actual.c_str());
        return false;
    }
    return true;
}

bool ReadExact(HANDLE pipe, void* buf, DWORD bytes) {
    auto* p = static_cast<uint8_t*>(buf);
    DWORD total = 0;
    while (total < bytes) {
        DWORD got = 0;
        if (!ReadFile(pipe, p + total, bytes - total, &got, nullptr) || got == 0) return false;
        total += got;
    }
    return true;
}

bool WriteExact(HANDLE pipe, const void* buf, DWORD bytes) {
    const auto* p = static_cast<const uint8_t*>(buf);
    DWORD total = 0;
    while (total < bytes) {
        DWORD put = 0;
        if (!WriteFile(pipe, p + total, bytes - total, &put, nullptr) || put == 0) return false;
        total += put;
    }
    return true;
}

HANDLE CreateRestrictedPipe(const std::wstring& fullPipeName, const std::wstring& userSid) {
    // Allow ONLY SYSTEM (SY), Administrators (BA), and the specific logged-in user SID;
    // never grant IU/Users/Everyone, and reject remote clients.
    const std::wstring sddl = L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;" + userSid + L")";
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, FALSE};
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
        return INVALID_HANDLE_VALUE;
    }
    sa.lpSecurityDescriptor = sd;
    HANDLE pipe = CreateNamedPipeW(
        fullPipeName.c_str(),
        PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        1,  // Single persistent client instance only.
        8192,
        8192,
        0,
        &sa);
    LocalFree(sd);
    return pipe;
}

int ProbeDesktop() {
    std::wstring deskName;
    const bool switched = SwitchThreadToInputDesktop(&deskName);
    wprintf(L"SwitchThreadToInputDesktop=%d UOI_NAME=%ls\n", int(switched), deskName.c_str());

    ComPtr<ID3D11Device> dev;
    ComPtr<ID3D11DeviceContext> ctx;
    D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
    HRESULT hr = D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_BGRA_SUPPORT,
                                   nullptr, 0, D3D11_SDK_VERSION, &dev, &fl, &ctx);
    wprintf(L"D3D11CreateDevice hr=0x%08lX\n", static_cast<unsigned long>(hr));
    if (FAILED(hr) || !dev) return 1;

    ComPtr<IDXGIDevice> dxgiDev;
    ComPtr<IDXGIAdapter> adapter;
    if (FAILED(dev.As(&dxgiDev)) || FAILED(dxgiDev->GetAdapter(&adapter))) return 1;

    ComPtr<IDXGIOutput> output;
    hr = adapter->EnumOutputs(0, &output);
    if (FAILED(hr) || !output) {
        wprintf(L"EnumOutputs(0) hr=0x%08lX\n", static_cast<unsigned long>(hr));
        return 1;
    }
    DXGI_OUTPUT_DESC od{};
    output->GetDesc(&od);
    wprintf(L"DXGI_OUTPUT_DESC.DeviceName=%ls\n", od.DeviceName);

    ComPtr<IDXGIOutput1> output1;
    if (FAILED(output.As(&output1))) return 1;

    ComPtr<IDXGIOutputDuplication> dup;
    hr = output1->DuplicateOutput(dev.Get(), &dup);
    wprintf(L"DuplicateOutput hr=0x%08lX\n", static_cast<unsigned long>(hr));
    if (FAILED(hr) || !dup) return 1;

    DXGI_OUTDUPL_FRAME_INFO info{};
    ComPtr<IDXGIResource> res;
    hr = dup->AcquireNextFrame(500, &info, &res);
    wprintf(L"AcquireNextFrame hr=0x%08lX LastPresentTime=%lld\n", static_cast<unsigned long>(hr),
            static_cast<long long>(info.LastPresentTime.QuadPart));
    if (SUCCEEDED(hr)) dup->ReleaseFrame();
    return SUCCEEDED(hr) || hr == DXGI_ERROR_WAIT_TIMEOUT ? 0 : 1;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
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
    const std::filesystem::path expectedStreamer = ExeDir() / L"RinCast Streamer.exe";
    wchar_t selfBuf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, selfBuf, MAX_PATH);
    const bool requireSignature = VerifyAuthenticode(selfBuf);

    HANDLE pipe = CreateRestrictedPipe(fullPipeName, userSid);
    if (pipe == INVALID_HANDLE_VALUE) {
        fwprintf(stderr, L"[ERROR] CaptureHost: CreateNamedPipeW failed (err=%lu)\n", GetLastError());
        return 1;
    }

    std::thread stopWatcher([fullPipeName] {
        HANDLE ev = OpenEventW(SYNCHRONIZE, FALSE, kStopEventName);
        if (!ev) return;
        WaitForSingleObject(ev, INFINITE);
        CloseHandle(ev);
        g_stop.store(true, std::memory_order_relaxed);
        HANDLE wake = CreateFileW(fullPipeName.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0,
                                  nullptr);
        if (wake != INVALID_HANDLE_VALUE) CloseHandle(wake);
    });

    std::vector<INPUT> inputs;
    while (!g_stop.load(std::memory_order_relaxed)) {
        const BOOL connected = ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED;
        if (!connected || g_stop.load(std::memory_order_relaxed)) {
            DisconnectNamedPipe(pipe);
            continue;
        }

        if (VerifyPeerProcess(pipe, expectedStreamer, requireSignature)) {
            IpcHandshake hs{};
            if (ReadExact(pipe, &hs, sizeof(hs)) && hs.magic == kIpcMagic && hs.op == kOpAuth &&
                ConstantTimeEqual16(hs.nonce, expectedNonce)) {
                const uint32_t authOk = 1;
                if (WriteExact(pipe, &authOk, sizeof(authOk))) {
                    uint64_t lastSeq = 0;
                    while (!g_stop.load(std::memory_order_relaxed)) {
                        IpcInputHeader hdr{};
                        if (!ReadExact(pipe, &hdr, sizeof(hdr))) break;
                        if (hdr.magic != kIpcMagic || hdr.op != kOpSendInput || hdr.count == 0 ||
                            hdr.count > kMaxInputsPerBatch) {
                            break;
                        }
                        inputs.resize(hdr.count);
                        if (!ReadExact(pipe, inputs.data(), DWORD(hdr.count * sizeof(INPUT)))) break;

                        uint32_t reply = 0;
                        if (hdr.seq > lastSeq) {
                            lastSeq = hdr.seq;
                            SwitchThreadToInputDesktop();
                            UINT sent = SendInput(hdr.count, inputs.data(), sizeof(INPUT));
                            if (sent == 0 && SwitchThreadToInputDesktop()) {
                                sent = SendInput(hdr.count, inputs.data(), sizeof(INPUT));
                            }
                            reply = uint32_t(sent);
                        }
                        if (!WriteExact(pipe, &reply, sizeof(reply))) break;
                    }
                }
            } else {
                fwprintf(stderr, L"[WARN] CaptureHost: client failed nonce handshake\n");
            }
        }

        FlushFileBuffers(pipe);
        DisconnectNamedPipe(pipe);
    }

    CloseHandle(pipe);
    if (stopWatcher.joinable()) stopWatcher.join();
    return 0;
}
