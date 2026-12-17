// rincast-audio-setup: creates/removes the root-enumerated "RinCast Virtual
// Audio" device and installs its driver (what `devcon install` does).
//
//   rincast-audio-setup install <path\to\RinCastAudio.inf>
//   rincast-audio-setup remove
//   rincast-audio-setup status
//
// Must run elevated. Exit code 0 on success, 3010 when a reboot is required.
#include <windows.h>
#include <cfgmgr32.h>
#include <newdev.h>
#include <setupapi.h>

#include <cstdio>
#include <cwchar>
#include <string>
#include <vector>

#pragma comment(lib, "setupapi.lib")
#pragma comment(lib, "newdev.lib")

static const wchar_t kHardwareId[] = L"ROOT\\RinCastAudio\0";  // REG_MULTI_SZ
static const GUID kMediaClass = {0x4d36e96c, 0xe325, 0x11ce, {0xbf, 0xc1, 0x08, 0x00, 0x2b, 0xe1, 0x03, 0x18}};

static bool IsElevated() {
    HANDLE tok = nullptr;
    TOKEN_ELEVATION el{};
    DWORD sz = 0;
    const bool elevated = OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &tok) &&
                          GetTokenInformation(tok, TokenElevation, &el, sizeof(el), &sz) && el.TokenIsElevated != 0;
    if (tok) CloseHandle(tok);
    return elevated;
}

static bool HasHardwareId(HDEVINFO set, SP_DEVINFO_DATA& dev) {
    DWORD type = 0;
    DWORD reqBytes = 0;
    if (!SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, &type, nullptr, 0, &reqBytes)) {
        if (GetLastError() != ERROR_INSUFFICIENT_BUFFER) return false;
    }
    if (reqBytes == 0 || reqBytes > 65536) return false;
    std::vector<wchar_t> buf((reqBytes + sizeof(wchar_t) - 1) / sizeof(wchar_t) + 2, L'\0');
    if (!SetupDiGetDeviceRegistryPropertyW(set, &dev, SPDRP_HARDWAREID, &type, reinterpret_cast<BYTE*>(buf.data()),
                                           reqBytes, nullptr))
        return false;
    if (type != REG_MULTI_SZ && type != REG_SZ) return false;
    for (const wchar_t* p = buf.data(); *p; p += wcslen(p) + 1)
        if (_wcsicmp(p, L"ROOT\\RinCastAudio") == 0) return true;
    return false;
}

static int CountDevices(bool remove, int* failedOut = nullptr, bool* rebootRequiredOut = nullptr) {
    if (failedOut) *failedOut = 0;
    if (rebootRequiredOut) *rebootRequiredOut = false;
    HDEVINFO set = SetupDiGetClassDevsW(&kMediaClass, nullptr, nullptr, 0);
    if (set == INVALID_HANDLE_VALUE) {
        if (failedOut) {
            std::printf("SetupDiGetClassDevsW failed: %lu\n", GetLastError());
            *failedOut = 1;
        }
        return 0;
    }
    int count = 0;
    int failed = 0;
    bool rebootRequired = false;
    for (DWORD i = 0;; i++) {
        SP_DEVINFO_DATA dev{};
        dev.cbSize = sizeof(dev);
        if (!SetupDiEnumDeviceInfo(set, i, &dev)) break;
        if (!HasHardwareId(set, dev)) continue;
        if (remove) {
            if (!SetupDiCallClassInstaller(DIF_REMOVE, set, &dev)) {
                failed++;
                std::printf("Remove failed: %lu\n", GetLastError());
            } else {
                count++;
                SP_DEVINSTALL_PARAMS_W params{};
                params.cbSize = sizeof(params);
                if (SetupDiGetDeviceInstallParamsW(set, &dev, &params) &&
                    (params.Flags & (DI_NEEDREBOOT | DI_NEEDRESTART))) {
                    rebootRequired = true;
                }
            }
        } else {
            count++;
        }
    }
    SetupDiDestroyDeviceInfoList(set);
    if (failedOut) *failedOut = failed;
    if (rebootRequiredOut) *rebootRequiredOut = rebootRequired;
    return count;
}

// Owns the device info set, and removes the device node it registered unless told to keep it.
struct NewDevice {
    HDEVINFO set = INVALID_HANDLE_VALUE;
    SP_DEVINFO_DATA dev{sizeof(dev)};
    bool registered = false;

    NewDevice() = default;
    NewDevice(const NewDevice&) = delete;
    NewDevice& operator=(const NewDevice&) = delete;
    NewDevice(NewDevice&&) = delete;
    NewDevice& operator=(NewDevice&&) = delete;

    ~NewDevice() {
        if (registered && set != INVALID_HANDLE_VALUE && !SetupDiCallClassInstaller(DIF_REMOVE, set, &dev))
            std::printf("Could not remove the new device: %lu\n", GetLastError());
        if (set != INVALID_HANDLE_VALUE) SetupDiDestroyDeviceInfoList(set);
    }
};

static int Install(const wchar_t* infPath) {
    if (!IsElevated()) {
        std::printf("Administrator privileges are required to install the audio driver.\n");
        return 1;
    }
    if (!infPath || !infPath[0]) {
        std::printf("Invalid INF path (empty path)\n");
        return 1;
    }
    const DWORD needed = GetFullPathNameW(infPath, 0, nullptr, nullptr);
    if (needed == 0) {
        std::printf("Invalid INF path (GetFullPathNameW failed: %lu)\n", GetLastError());
        return 1;
    }
    std::vector<wchar_t> fullInf(size_t(needed) + 1, L'\0');
    const DWORD fullLen = GetFullPathNameW(infPath, static_cast<DWORD>(fullInf.size()), fullInf.data(), nullptr);
    if (fullLen == 0 || fullLen >= fullInf.size()) {
        std::printf("Invalid INF path (GetFullPathNameW failed: %lu)\n", GetLastError());
        return 1;
    }
    const DWORD attrs = GetFileAttributesW(fullInf.data());
    if (attrs == INVALID_FILE_ATTRIBUTES || (attrs & FILE_ATTRIBUTE_DIRECTORY)) {
        std::printf("INF file not found: %ls\n", fullInf.data());
        return 1;
    }

    int enumFailed = 0;
    const int existing = CountDevices(false, &enumFailed);
    if (enumFailed > 0) return 1;

    BOOL reboot = FALSE;
    NewDevice created;
    if (existing == 0) {
        created.set = SetupDiCreateDeviceInfoList(&kMediaClass, nullptr);
        if (created.set == INVALID_HANDLE_VALUE) {
            std::printf("SetupDiCreateDeviceInfoList failed: %lu\n", GetLastError());
            return 1;
        }
        if (!SetupDiCreateDeviceInfoW(created.set, L"MEDIA", &kMediaClass, nullptr, nullptr, DICD_GENERATE_ID, &created.dev)) {
            std::printf("SetupDiCreateDeviceInfo failed: %lu\n", GetLastError());
            return 1;
        }
        if (!SetupDiSetDeviceRegistryPropertyW(created.set, &created.dev, SPDRP_HARDWAREID,
                                               reinterpret_cast<const BYTE*>(kHardwareId), sizeof(kHardwareId))) {
            std::printf("Set hardware id failed: %lu\n", GetLastError());
            return 1;
        }
        if (!SetupDiCallClassInstaller(DIF_REGISTERDEVICE, created.set, &created.dev)) {
            std::printf("Register device failed: %lu\n", GetLastError());
            return 1;
        }
        created.registered = true;
    }
    if (!UpdateDriverForPlugAndPlayDevicesW(nullptr, L"ROOT\\RinCastAudio", fullInf.data(), INSTALLFLAG_FORCE, &reboot)) {
        const DWORD err = GetLastError();
        std::printf("Driver installation failed: 0x%08lx%s\n", err,
                    err == 0xE0000247 || err == ERROR_FILE_NOT_FOUND
                        ? " (driver signature rejected: enable test signing or use a Microsoft-signed package)"
                        : "");
        return 2;  // ~NewDevice removes the device node this run created
    }
    created.registered = false;  // installed: the device stays
    std::printf("RinCast Virtual Audio installed%s\n", reboot ? " (reboot required)" : "");
    return reboot ? 3010 : 0;
}

int wmain(int argc, wchar_t** argv) {
    if (argc >= 3 && _wcsicmp(argv[1], L"install") == 0) return Install(argv[2]);
    if (argc >= 2 && _wcsicmp(argv[1], L"remove") == 0) {
        if (!IsElevated()) {
            std::printf("Administrator privileges are required to remove the audio driver.\n");
            return 1;
        }
        int failed = 0;
        bool rebootRequired = false;
        const int removed = CountDevices(true, &failed, &rebootRequired);
        if (failed > 0) {
            std::printf("Removed %d device(s), %d failed. Close apps using RinCast audio or reboot Windows to finish removal.\n",
                        removed, failed);
            return 2;
        }
        std::printf("Removed %d device(s)%s\n", removed, rebootRequired ? " (reboot required)" : "");
        return rebootRequired ? 3010 : 0;
    }
    if (argc >= 2 && _wcsicmp(argv[1], L"status") == 0) {
        int enumFailed = 0;
        const int n = CountDevices(false, &enumFailed);
        if (enumFailed > 0) return 1;
        std::printf("%d RinCast audio device(s) present\n", n);
        return n > 0 ? 0 : 1;
    }
    std::printf("usage: rincast-audio-setup install <inf> | remove | status\n");
    return 1;
}

