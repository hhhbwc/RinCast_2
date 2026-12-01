#include "util.h"

#include <dpapi.h>
#include <shellapi.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <wtsapi32.h>

#include <atomic>
#include <climits>
#include <fstream>

#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "wtsapi32.lib")

namespace rcs {

std::wstring Widen(const std::string& s) {
    if (s.empty() || s.size() > size_t(INT_MAX)) return {};
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    if (n <= 0) return {};
    std::wstring out(size_t(n), L'\0');
    if (MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n) <= 0) return {};
    return out;
}

std::string Narrow(const std::wstring& s) {
    if (s.empty() || s.size() > size_t(INT_MAX)) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0, nullptr, nullptr);
    if (n <= 0) return {};
    std::string out(size_t(n), '\0');
    if (WideCharToMultiByte(CP_UTF8, 0, s.data(), int(s.size()), out.data(), n, nullptr, nullptr) <= 0) return {};
    return out;
}

namespace {
std::atomic<bool> g_serviceChildMode{false};

std::filesystem::path ProgramDataDirPath() {
    PWSTR path = nullptr;
    std::filesystem::path p;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr, &path)) && path) {
        p = std::filesystem::path(path) / L"RinCast";
        CoTaskMemFree(path);
    } else {
        p = std::filesystem::path(L"C:\\ProgramData\\RinCast");
    }
    return p;
}
}  // namespace

void SetServiceChildMode(bool on) { g_serviceChildMode.store(on, std::memory_order_relaxed); }

bool IsServiceChildMode() { return g_serviceChildMode.load(std::memory_order_relaxed); }

bool IsRunningAsSystem() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    BYTE buf[SECURITY_MAX_SID_SIZE + sizeof(TOKEN_USER)]{};
    DWORD size = 0;
    const bool ok = GetTokenInformation(token, TokenUser, buf, sizeof(buf), &size) != FALSE;
    CloseHandle(token);
    if (!ok) return false;
    const auto* tu = reinterpret_cast<const TOKEN_USER*>(buf);
    return IsWellKnownSid(tu->User.Sid, WinLocalSystemSid) != FALSE;
}

MigrationStatus TryMigrateUserDataToProgramData() {
    const std::filesystem::path programDataDir = ProgramDataDirPath();
    std::error_code ec;
    std::filesystem::create_directories(programDataDir, ec);
    const std::filesystem::path okMarker = programDataDir / L"migrated.ok";
    const std::filesystem::path statusMarker = programDataDir / L"migrated.status";
    if (std::filesystem::exists(okMarker, ec)) return MigrationStatus::Done;

    const DWORD sessionId = WTSGetActiveConsoleSessionId();
    if (sessionId == 0xFFFFFFFF) {
        WriteFileAtomic(statusMarker, "skipped-no-user\n");
        return MigrationStatus::SkippedNoUser;
    }
    HANDLE userToken = nullptr;
    if (!WTSQueryUserToken(sessionId, &userToken) || !userToken) {
        WriteFileAtomic(statusMarker, "skipped-no-user\n");
        return MigrationStatus::SkippedNoUser;
    }

    std::filesystem::path oldSettings;
    PWSTR userLocal = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, userToken, &userLocal)) && userLocal) {
        oldSettings = std::filesystem::path(userLocal) / L"RinCast" / L"settings.json";
        CoTaskMemFree(userLocal);
    }
    CloseHandle(userToken);

    if (oldSettings.empty() || !std::filesystem::exists(oldSettings, ec)) {
        WriteFileAtomic(okMarker, "done-no-source\n");
        WriteFileAtomic(statusMarker, "done\n");
        return MigrationStatus::Done;
    }

    const std::filesystem::path dstSettings = programDataDir / L"settings.json";
    if (std::filesystem::exists(dstSettings, ec)) {
        // Allow overwriting only if target is an uninitialized/default file (empty serverId).
        std::vector<uint8_t> existingBytes;
        if (ReadFileBytes(dstSettings, existingBytes)) {
            try {
                const json existing = json::parse(existingBytes.begin(), existingBytes.end());
                if (existing.is_object() && existing.contains("serverId") && existing["serverId"].is_string() &&
                    !existing["serverId"].get<std::string>().empty()) {
                    WriteFileAtomic(okMarker, "done-existing\n");
                    WriteFileAtomic(statusMarker, "done\n");
                    return MigrationStatus::Done;
                }
            } catch (...) {
            }
        }
    }

    // Preserve an untouched backup before mutating DPAPI-protected fields.
    std::filesystem::copy_file(oldSettings, programDataDir / L"settings.json.migrated",
                               std::filesystem::copy_options::overwrite_existing, ec);
    std::vector<uint8_t> srcBytes;
    if (!ReadFileBytes(oldSettings, srcBytes)) {
        WriteFileAtomic(statusMarker, "failed\n");
        return MigrationStatus::Failed;
    }
    try {
        json j = json::parse(srcBytes.begin(), srcBytes.end());
        if (j.is_object() && j.contains("cloudRefreshTokenProtected") &&
            j["cloudRefreshTokenProtected"].is_string()) {
            const std::string enc = j["cloudRefreshTokenProtected"].get<std::string>();
            if (!enc.empty() && !UnprotectString(enc).has_value()) {
                j["cloudRefreshTokenProtected"] = "";
                j["needsReauth"] = true;
            }
        }
        if (!WriteFileAtomic(dstSettings, j.dump(2))) {
            WriteFileAtomic(statusMarker, "failed\n");
            return MigrationStatus::Failed;
        }
    } catch (...) {
        WriteFileAtomic(statusMarker, "failed\n");
        return MigrationStatus::Failed;
    }

    WriteFileAtomic(okMarker, "done\n");
    WriteFileAtomic(statusMarker, "done\n");
    return MigrationStatus::Done;
}

std::filesystem::path DataDir() {
    static const std::filesystem::path dir = [] {
        wchar_t custom[MAX_PATH]{};
        const DWORD customLen = GetEnvironmentVariableW(L"RINCAST_DATA_DIR", custom, MAX_PATH);
        std::filesystem::path p;
        if (customLen > 0 && customLen < MAX_PATH) {
            p = std::filesystem::path(custom);
        } else if (IsServiceChildMode() || IsRunningAsSystem()) {
            p = ProgramDataDirPath();
        } else {
            PWSTR path = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &path))) {
                p = std::filesystem::path(path) / L"RinCast";
                CoTaskMemFree(path);
            } else {
                p = std::filesystem::temp_directory_path() / L"RinCast";
            }
        }
        std::error_code ec;
        std::filesystem::create_directories(p, ec);
        return p;
    }();
    return dir;
}

std::filesystem::path ExeDir() {
    wchar_t buf[MAX_PATH];
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(buf).parent_path();
}

std::optional<std::wstring> RegReadString(HKEY root, const wchar_t* key, const wchar_t* value) {
    DWORD size = 0;
    if (RegGetValueW(root, key, value, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, nullptr, &size) != ERROR_SUCCESS)
        return std::nullopt;
    std::wstring out(size / sizeof(wchar_t), L'\0');
    if (RegGetValueW(root, key, value, RRF_RT_REG_SZ | RRF_RT_REG_EXPAND_SZ, nullptr, out.data(), &size) !=
        ERROR_SUCCESS)
        return std::nullopt;
    out.resize(wcslen(out.c_str()));
    return out;
}

std::optional<DWORD> RegReadDword(HKEY root, const wchar_t* key, const wchar_t* value) {
    DWORD data = 0, size = sizeof(data);
    if (RegGetValueW(root, key, value, RRF_RT_REG_DWORD, nullptr, &data, &size) != ERROR_SUCCESS) return std::nullopt;
    return data;
}

bool RegWriteString(HKEY root, const wchar_t* key, const wchar_t* value, const std::wstring& data) {
    return RegSetKeyValueW(root, key, value, REG_SZ, data.c_str(), DWORD((data.size() + 1) * sizeof(wchar_t))) ==
           ERROR_SUCCESS;
}

bool RegDeleteValue(HKEY root, const wchar_t* key, const wchar_t* value) {
    return RegDeleteKeyValueW(root, key, value) == ERROR_SUCCESS;
}

static const char kB64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::string Base64Encode(const void* data, size_t size) {
    if (!data || size == 0) return {};
    const auto* p = static_cast<const uint8_t*>(data);
    std::string out;
    out.reserve((size + 2) / 3 * 4);
    for (size_t i = 0; i < size; i += 3) {
        const uint32_t n = (uint32_t(p[i]) << 16) | (i + 1 < size ? uint32_t(p[i + 1]) << 8 : 0) |
                           (i + 2 < size ? uint32_t(p[i + 2]) : 0);
        out += kB64[(n >> 18) & 63];
        out += kB64[(n >> 12) & 63];
        out += i + 1 < size ? kB64[(n >> 6) & 63] : '=';
        out += i + 2 < size ? kB64[n & 63] : '=';
    }
    return out;
}

std::vector<uint8_t> Base64Decode(const std::string& s) {
    std::vector<uint8_t> out;
    uint32_t buf = 0;
    int bits = 0;
    for (char c : s) {
        const char* pos = strchr(kB64, c);
        if (c == '=' || !pos || !c) continue;
        buf = (buf << 6) | uint32_t(pos - kB64);
        bits += 6;
        if (bits >= 8) {
            bits -= 8;
            out.push_back(uint8_t(buf >> bits));
        }
    }
    return out;
}

std::string ProtectString(const std::string& plain) {
    if (plain.empty()) return {};
    DATA_BLOB in{DWORD(plain.size()), reinterpret_cast<BYTE*>(const_cast<char*>(plain.data()))};
    DATA_BLOB out{};
    if (!CryptProtectData(&in, L"RinCast", nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out)) return {};
    std::string b64 = Base64Encode(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return b64;
}

std::optional<std::string> UnprotectString(const std::string& b64) {
    if (b64.empty()) return std::string{};
    auto bytes = Base64Decode(b64);
    if (bytes.empty()) return std::nullopt;
    DATA_BLOB in{DWORD(bytes.size()), bytes.data()};
    DATA_BLOB out{};
    if (!CryptUnprotectData(&in, nullptr, nullptr, nullptr, nullptr, CRYPTPROTECT_UI_FORBIDDEN, &out))
        return std::nullopt;
    std::string plain(reinterpret_cast<char*>(out.pbData), out.cbData);
    SecureZeroMemory(out.pbData, out.cbData);
    LocalFree(out.pbData);
    return plain;
}

bool ReadFileBytes(const std::filesystem::path& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    const std::streampos endPos = f.tellg();
    if (endPos < 0) return false;
    const size_t len = size_t(endPos);
    out.resize(len);
    if (len == 0) return true;
    f.seekg(0);
    f.read(reinterpret_cast<char*>(out.data()), std::streamsize(len));
    return bool(f);
}

bool WriteFileAtomic(const std::filesystem::path& path, const std::string& data) {
    const auto tmp = path.wstring() + L".tmp";
    {
        std::ofstream f(tmp, std::ios::binary | std::ios::trunc);
        if (!f) return false;
        f.write(data.data(), std::streamsize(data.size()));
        if (!f) return false;
    }
    return MoveFileExW(tmp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
}

std::string ComputerName() {
    wchar_t buf[256];
    DWORD size = 256;
    if (GetComputerNameExW(ComputerNamePhysicalDnsHostname, buf, &size)) return Narrow(buf);
    return "PC";
}

std::string WindowsVersion() {
    const auto build = RegReadString(HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows NT\\CurrentVersion",
                                     L"CurrentBuildNumber")
                           .value_or(L"");
    const int buildNumber = _wtoi(build.c_str());
    return std::string(buildNumber >= 22000 ? "Windows 11" : "Windows 10") + " (" + Narrow(build) + ")";
}

std::string HResultString(HRESULT hr) {
    char buf[32];
    sprintf_s(buf, "0x%08lX", static_cast<unsigned long>(hr));
    return buf;
}

int RunElevated(const std::wstring& exe, const std::wstring& args, bool wait) {
    SHELLEXECUTEINFOW sei{sizeof(sei)};
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NO_CONSOLE;
    sei.lpVerb = L"runas";
    sei.lpFile = exe.c_str();
    sei.lpParameters = args.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) return -1;
    DWORD code = 0;
    if (wait && sei.hProcess) {
        WaitForSingleObject(sei.hProcess, 60000);
        GetExitCodeProcess(sei.hProcess, &code);
    }
    if (sei.hProcess) CloseHandle(sei.hProcess);
    return int(code);
}

bool IsElevated() {
    HANDLE token = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    TOKEN_ELEVATION el{};
    DWORD size = 0;
    const bool ok = GetTokenInformation(token, TokenElevation, &el, sizeof(el), &size);
    CloseHandle(token);
    return ok && el.TokenIsElevated;
}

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

int RunHidden(const std::wstring& commandLine, DWORD timeoutMs) {
    STARTUPINFOW si{sizeof(si)};
    si.dwFlags = STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = commandLine;
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi))
        return -1;
    WaitForSingleObject(pi.hProcess, timeoutMs);
    DWORD code = DWORD(-1);
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return int(code);
}

bool IsProcessRunning(const wchar_t* exeName) {
    if (!exeName || !*exeName) return false;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{sizeof(pe)};
    bool found = false;
    for (BOOL ok = Process32FirstW(snap, &pe); ok; ok = Process32NextW(snap, &pe)) {
        if (_wcsicmp(pe.szExeFile, exeName) == 0) {
            found = true;
            break;
        }
    }
    CloseHandle(snap);
    return found;
}

}  // namespace rcs
