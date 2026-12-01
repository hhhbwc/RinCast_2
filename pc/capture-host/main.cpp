// RinCast Capture Host (LocalSystem, active console session):
// Headless privileged helper with zero windows, zero tray, zero WebView2, zero HKCU,
// and zero ShellExecute. Switches to the active input desktop (Default / Winlogon / UAC)
// and executes SendInput requests forwarded by the user-context RinCast Streamer over
// a local-only Named Pipe.
#include <windows.h>
#include <sddl.h>

#include <atomic>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr const wchar_t* kPipeName = L"\\\\.\\pipe\\RinCast.CaptureHost";
constexpr const wchar_t* kStopEventName = L"Global\\RinCast.Service.Stop";
constexpr uint32_t kIpcMagic = 0x52434348u;  // "RCCH"
constexpr uint32_t kOpPing = 0;
constexpr uint32_t kOpSendInput = 1;
constexpr uint32_t kMaxInputsPerBatch = 64;

struct IpcHeader {
    uint32_t magic;
    uint32_t op;
    uint32_t count;
};

std::atomic<bool> g_stop{false};

bool SwitchThreadToInputDesktop() {
    HDESK inputDesk = OpenInputDesktop(0, FALSE,
                                       DESKTOP_READOBJECTS | DESKTOP_WRITEOBJECTS |
                                           DESKTOP_CREATEWINDOW | DESKTOP_SWITCHDESKTOP |
                                           GENERIC_READ | GENERIC_WRITE);
    if (!inputDesk) {
        inputDesk = OpenInputDesktop(0, FALSE, MAXIMUM_ALLOWED);
        if (!inputDesk) return false;
    }
    auto desktopName = [](HDESK desk) -> std::wstring {
        if (!desk) return {};
        wchar_t name[256]{};
        DWORD needed = 0;
        if (!GetUserObjectInformationW(desk, UOI_NAME, name, sizeof(name), &needed)) return {};
        return name;
    };
    const std::wstring target = desktopName(inputDesk);
    const std::wstring current = desktopName(GetThreadDesktop(GetCurrentThreadId()));
    bool ok = true;
    if (target.empty() || target != current) {
        ok = SetThreadDesktop(inputDesk) != FALSE;
    }
    CloseDesktop(inputDesk);
    return ok;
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

void HandleClient(HANDLE pipe) {
    std::vector<INPUT> inputs;
    while (!g_stop.load(std::memory_order_relaxed)) {
        IpcHeader hdr{};
        if (!ReadExact(pipe, &hdr, sizeof(hdr))) break;
        if (hdr.magic != kIpcMagic) break;

        uint32_t reply = 0;
        if (hdr.op == kOpPing) {
            reply = 1;
        } else if (hdr.op == kOpSendInput && hdr.count > 0 && hdr.count <= kMaxInputsPerBatch) {
            inputs.resize(hdr.count);
            if (!ReadExact(pipe, inputs.data(), DWORD(hdr.count * sizeof(INPUT)))) break;
            SwitchThreadToInputDesktop();
            UINT sent = SendInput(hdr.count, inputs.data(), sizeof(INPUT));
            if (sent == 0 && SwitchThreadToInputDesktop()) {
                sent = SendInput(hdr.count, inputs.data(), sizeof(INPUT));
            }
            reply = uint32_t(sent);
        } else {
            break;
        }
        if (!WriteExact(pipe, &reply, sizeof(reply))) break;
    }
    FlushFileBuffers(pipe);
    DisconnectNamedPipe(pipe);
    CloseHandle(pipe);
}

HANDLE CreateRestrictedPipe() {
    // Allow SYSTEM (SY), Administrators (BA), and Interactive local users (IU); reject remote clients.
    SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, FALSE};
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (ConvertStringSecurityDescriptorToSecurityDescriptorW(
            L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;IU)", SDDL_REVISION_1, &sd, nullptr)) {
        sa.lpSecurityDescriptor = sd;
    }
    HANDLE pipe = CreateNamedPipeW(
        kPipeName,
        PIPE_ACCESS_DUPLEX,
        PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
        PIPE_UNLIMITED_INSTANCES,
        4096,
        4096,
        0,
        sa.lpSecurityDescriptor ? &sa : nullptr);
    if (sd) LocalFree(sd);
    return pipe;
}

}  // namespace

int wmain(int /*argc*/, wchar_t** /*argv*/) {
    std::thread stopWatcher([] {
        HANDLE ev = OpenEventW(SYNCHRONIZE, FALSE, kStopEventName);
        if (!ev) return;
        WaitForSingleObject(ev, INFINITE);
        CloseHandle(ev);
        g_stop.store(true, std::memory_order_relaxed);
        // Unblock ConnectNamedPipe by briefly touching the pipe.
        HANDLE wake = CreateFileW(kPipeName, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (wake != INVALID_HANDLE_VALUE) CloseHandle(wake);
    });

    while (!g_stop.load(std::memory_order_relaxed)) {
        HANDLE pipe = CreateRestrictedPipe();
        if (pipe == INVALID_HANDLE_VALUE) {
            Sleep(250);
            continue;
        }
        const BOOL connected = ConnectNamedPipe(pipe, nullptr) || GetLastError() == ERROR_PIPE_CONNECTED;
        if (!connected || g_stop.load(std::memory_order_relaxed)) {
            CloseHandle(pipe);
            continue;
        }
        std::thread(HandleClient, pipe).detach();
    }

    if (stopWatcher.joinable()) stopWatcher.join();
    return 0;
}
