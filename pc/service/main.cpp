// RinCast Windows Service (LocalSystem, Session 0):
// Supervises two processes inside a KILL_ON_JOB_CLOSE Job Object:
//   1. RinCast Capture.exe (LocalSystem, active console session): headless input/capture host
//      listening on an authenticated random-named local pipe restricted to SYSTEM/Admins/user SID.
//   2. RinCast Streamer.exe (logged-in user token via WTSQueryUserToken + CreateEnvironmentBlock):
//      UI, tray, WebView2, SteamVR, audio defaults, and user settings under %LOCALAPPDATA%\RinCast.
#include <windows.h>
#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>
#include <shlobj.h>
#include <tlhelp32.h>
#include <userenv.h>
#include <wtsapi32.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>

#include "autostart_policy.h"
#include "pipe_reconnect_policy.h"
#include "service_protocol.h"

namespace {

constexpr const wchar_t* kServiceName = L"RinCastService";
constexpr const wchar_t* kDisplayName = L"RinCast Streaming Service";
constexpr const wchar_t* kDescription =
    L"Supervises RinCast Capture (secure desktop input) and user-context RinCast Streamer.";
constexpr const wchar_t* kCaptureStopEventName = L"Global\\RinCast.Capture.Stop";
constexpr const wchar_t* kStreamerStopEventName = L"Global\\RinCast.Streamer.Stop";

SERVICE_STATUS_HANDLE g_statusHandle = nullptr;
SERVICE_STATUS g_status{};
HANDLE g_stopEvent = nullptr;
HANDLE g_sessionEvent = nullptr;

std::filesystem::path ExeDir() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(buf).parent_path();
}

std::wstring RandomHex16() {
    uint8_t bytes[16]{};
    if (!BCRYPT_SUCCESS(BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG))) {
        OutputDebugStringW(L"[ERROR] RinCastService: BCryptGenRandom failed\n");
        ExitProcess(1);
    }
    wchar_t out[33]{};
    for (int i = 0; i < 16; ++i) swprintf_s(out + i * 2, 3, L"%02x", bytes[i]);
    return out;
}

std::string NarrowAscii(const std::wstring& s) {
    std::string out;
    out.reserve(s.size());
    for (wchar_t c : s) out.push_back(c < 128 ? char(c) : '?');
    return out;
}

void ReportStatus(DWORD state, DWORD exitCode = NO_ERROR, DWORD waitHint = 0) {
    static DWORD checkPoint = 1;
    g_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    g_status.dwCurrentState = state;
    g_status.dwWin32ExitCode = exitCode;
    g_status.dwWaitHint = waitHint;
    if (state == SERVICE_START_PENDING) {
        g_status.dwControlsAccepted = 0;
    } else {
        g_status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN | SERVICE_ACCEPT_SESSIONCHANGE;
    }
    if (state == SERVICE_RUNNING || state == SERVICE_STOPPED) {
        g_status.dwCheckPoint = 0;
    } else {
        g_status.dwCheckPoint = checkPoint++;
    }
    if (g_statusHandle) SetServiceStatus(g_statusHandle, &g_status);
}

DWORD WINAPI ServiceCtrlHandler(DWORD control, DWORD eventType, LPVOID /*eventData*/, LPVOID /*context*/) {
    switch (control) {
        case SERVICE_CONTROL_STOP:
        case SERVICE_CONTROL_SHUTDOWN:
            ReportStatus(SERVICE_STOP_PENDING, NO_ERROR, 28000);
            if (g_stopEvent) SetEvent(g_stopEvent);
            return NO_ERROR;
        case SERVICE_CONTROL_SESSIONCHANGE:
            if (eventType == WTS_CONSOLE_CONNECT || eventType == WTS_CONSOLE_DISCONNECT ||
                eventType == WTS_REMOTE_CONNECT || eventType == WTS_REMOTE_DISCONNECT ||
                eventType == WTS_SESSION_LOGON || eventType == WTS_SESSION_LOGOFF ||
                eventType == WTS_SESSION_UNLOCK) {
                if (g_sessionEvent) SetEvent(g_sessionEvent);
            }
            return NO_ERROR;
        case SERVICE_CONTROL_INTERROGATE:
            return NO_ERROR;
        default:
            return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

// outErr carries the real failure reason back to the caller: this function logs and closes handles
// before returning, and both clobber the thread's last-error, so ServiceMain cannot read it there.
HANDLE CreateChildJobObject(DWORD* outErr = nullptr) {
    if (outErr) *outErr = NO_ERROR;
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) {
        const DWORD err = GetLastError();
        if (outErr) *outErr = err;
        wchar_t msg[160]{};
        swprintf_s(msg, L"[ERROR] RinCastService: CreateJobObjectW failed (err=%lu)\n", err);
        OutputDebugStringW(msg);
        return nullptr;
    }
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
        const DWORD err = GetLastError();
        if (outErr) *outErr = err;
        wchar_t msg[160]{};
        swprintf_s(msg, L"[ERROR] RinCastService: SetInformationJobObject(KILL_ON_JOB_CLOSE) failed (err=%lu)\n", err);
        OutputDebugStringW(msg);
        CloseHandle(job);
        return nullptr;
    }
    return job;
}

bool QueryConsoleUserInfo(DWORD sessionId, std::wstring& outSid, std::filesystem::path& outPipeInfoPath) {
    outSid.clear();
    outPipeInfoPath.clear();
    if (sessionId == 0xFFFFFFFF) return false;
    HANDLE userToken = nullptr;
    if (!WTSQueryUserToken(sessionId, &userToken) || !userToken) return false;

    BYTE buf[SECURITY_MAX_SID_SIZE + sizeof(TOKEN_USER)]{};
    DWORD size = 0;
    const BOOL ok = GetTokenInformation(userToken, TokenUser, buf, sizeof(buf), &size);
    if (ok) {
        LPWSTR sidStr = nullptr;
        const auto* tu = reinterpret_cast<const TOKEN_USER*>(buf);
        if (ConvertSidToStringSidW(tu->User.Sid, &sidStr) && sidStr) {
            outSid = sidStr;
            LocalFree(sidStr);
        }
    }
    PWSTR localAppData = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, userToken, &localAppData)) && localAppData) {
        outPipeInfoPath = std::filesystem::path(localAppData) / L"RinCast" / L"capture-pipe.json";
        CoTaskMemFree(localAppData);
    } else {
        // Fallback when Shell known-folder lookup fails transiently (e.g. early logon or locked session).
        wchar_t profileDir[MAX_PATH]{};
        DWORD cch = DWORD(std::size(profileDir));
        if (GetUserProfileDirectoryW(userToken, profileDir, &cch) && profileDir[0] != L'\0') {
            outPipeInfoPath = std::filesystem::path(profileDir) / L"AppData" / L"Local" / L"RinCast" /
                              L"capture-pipe.json";
        }
    }
    CloseHandle(userToken);
    return !outSid.empty() && !outPipeInfoPath.empty();
}

// Creates Global\RinCast.Streamer.Stop with explicit SDDL granting SYNCHRONIZE (0x00100000) only
// to the specific logged-in user SID so medium-IL RinCast Streamer can wait on it without being
// able to signal it from an unrelated unprivileged process.
//
// D:P (protected) matters as much as the ACEs: without it the DACL also inherits the ACEs on
// \BaseNamedObjects, which grant LocalService and NetworkService GENERIC_WRITE - i.e.
// EVENT_MODIFY_STATE. Any NetworkService process could then signal a shutdown and the Streamer
// would exit on kCmdServiceStop.
HANDLE CreateUserStreamerStopEvent(const std::wstring& userSid) {
    const std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x00100000;;;" + userSid + L")";
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
        return nullptr;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    HANDLE ev = CreateEventW(&sa, TRUE, FALSE, kStreamerStopEventName);
    if (ev && GetLastError() == ERROR_ALREADY_EXISTS) {
        OutputDebugStringW(L"[WARN] RinCastService: Streamer stop event already existed; refreshing per-user DACL\n");
        BOOL daclPresent = FALSE, daclDefaulted = FALSE;
        PACL dacl = nullptr;
        if (GetSecurityDescriptorDacl(sd, &daclPresent, &dacl, &daclDefaulted) && daclPresent && dacl) {
            SetSecurityInfo(ev, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, dacl, nullptr);
        }
    }
    if (ev) ResetEvent(ev);
    LocalFree(sd);
    return ev;
}

// Global\RinCast.Capture.Stop is only ever waited on by SYSTEM - this service and RinCast Capture,
// which opens it with SYNCHRONIZE - so it needs no ACE for anybody else and GA already covers
// SYSTEM. It used to be created with lpEventAttributes == nullptr, which hands it the creator's
// default SD plus the ACEs inherited from \BaseNamedObjects, including GENERIC_WRITE for
// LocalService and NetworkService. D:P stops the inheritance.
HANDLE CreateCaptureStopEvent() {
    const wchar_t* sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)";
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl, SDDL_REVISION_1, &sd, nullptr)) {
        OutputDebugStringW(L"[WARN] RinCastService: could not build the capture stop event DACL\n");
        return nullptr;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    HANDLE ev = CreateEventW(&sa, TRUE, FALSE, kCaptureStopEventName);
    if (ev && GetLastError() == ERROR_ALREADY_EXISTS) {
        // An event left over from an older build still carries the inherited DACL; SYSTEM has GA and
        // therefore WRITE_DAC, so refreshing it here is what makes the tightening take effect.
        OutputDebugStringW(L"[WARN] RinCastService: capture stop event already existed; refreshing DACL\n");
        BOOL daclPresent = FALSE, daclDefaulted = FALSE;
        PACL dacl = nullptr;
        if (GetSecurityDescriptorDacl(sd, &daclPresent, &dacl, &daclDefaulted) && daclPresent && dacl) {
            SetSecurityInfo(ev, SE_KERNEL_OBJECT, DACL_SECURITY_INFORMATION, nullptr, nullptr, dacl, nullptr);
        }
    }
    if (ev) ResetEvent(ev);
    LocalFree(sd);
    return ev;
}

bool HasReparsePointInPath(const std::filesystem::path& target) {
    std::filesystem::path cur = target;
    while (!cur.empty()) {
        const DWORD attrs = GetFileAttributesW(cur.c_str());
        if (attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT)) return true;
        const std::filesystem::path parent = cur.parent_path();
        if (parent == cur) break;
        cur = parent;
    }
    return false;
}

// Writes %LOCALAPPDATA%\RinCast\capture-pipe.json with ACL restricted to SYSTEM, Admins, and the user SID
// so pipe name + nonce never appear in process command lines (PEB/WMI).
// Impersonates the target user token around filesystem operations so reparse-point/TOCTOU races inside
// user-writable %LOCALAPPDATA% can never execute a MoveFileExW under LocalSystem privileges.
bool WritePipeInfoFile(DWORD sessionId, const std::filesystem::path& path, const std::wstring& userSid,
                       const std::wstring& pipeName, const std::wstring& nonceHex, DWORD capturePid) {
    if (path.empty() || userSid.empty() || sessionId == 0xFFFFFFFF) return false;
    HANDLE userToken = nullptr;
    if (!WTSQueryUserToken(sessionId, &userToken) || !userToken) return false;
    if (!ImpersonateLoggedOnUser(userToken)) {
        CloseHandle(userToken);
        return false;
    }
    struct RevertGuard {
        HANDLE token;
        ~RevertGuard() {
            RevertToSelf();
            CloseHandle(token);
        }
    } revert{userToken};

    if (HasReparsePointInPath(path.parent_path()) || HasReparsePointInPath(path)) return false;
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    if (HasReparsePointInPath(path.parent_path())) return false;
    const DWORD existingAttrs = GetFileAttributesW(path.c_str());
    if (existingAttrs != INVALID_FILE_ATTRIBUTES && (existingAttrs & FILE_ATTRIBUTE_REPARSE_POINT)) return false;

    const std::wstring sddl = L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GR;;;" + userSid + L")";
    PSECURITY_DESCRIPTOR sd = nullptr;
    if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1, &sd, nullptr)) {
        return false;
    }
    SECURITY_ATTRIBUTES sa{sizeof(sa), sd, FALSE};
    const std::filesystem::path tmpPath =
        path.parent_path() / (path.filename().wstring() + L".tmp." + RandomHex16());
    if (HasReparsePointInPath(tmpPath)) {
        LocalFree(sd);
        return false;
    }
    DeleteFileW(tmpPath.c_str());
    HANDLE f = CreateFileW(tmpPath.c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    LocalFree(sd);
    if (f == INVALID_HANDLE_VALUE) return false;
    BY_HANDLE_FILE_INFORMATION bhfi{};
    if (!GetFileInformationByHandle(f, &bhfi) || (bhfi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        CloseHandle(f);
        DeleteFileW(tmpPath.c_str());
        return false;
    }

    const std::string body = "{\"pipe\":\"" + NarrowAscii(pipeName) + "\",\"nonce\":\"" + NarrowAscii(nonceHex) +
                             "\",\"pid\":" + std::to_string(capturePid) + "}\n";
    DWORD written = 0;
    const BOOL wroteOk = WriteFile(f, body.data(), DWORD(body.size()), &written, nullptr) && written == DWORD(body.size());
    CloseHandle(f);
    if (!wroteOk || HasReparsePointInPath(path)) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    bool moved = false;
    for (int attempt = 0; attempt < 8; ++attempt) {
        if (MoveFileExW(tmpPath.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
            moved = true;
            break;
        }
        const DWORD err = GetLastError();
        if (err != ERROR_ACCESS_DENIED && err != ERROR_SHARING_VIOLATION) break;
        Sleep(1);
    }
    if (!moved) {
        DeleteFileW(tmpPath.c_str());
        return false;
    }
    return true;
}

// Mirrors WritePipeInfoFile's impersonation: capture-pipe.json lives in a user-writable directory,
// so a check-then-act performed with LocalSystem privileges can be raced by the owner of that
// directory. When the session is already gone there is no token to impersonate - and no logged-in
// user left to race us either - so the delete falls back to SYSTEM with the same reparse checks
// rather than leaving the pipe name and nonce on disk.
void DeletePipeInfoFile(DWORD sessionId, const std::filesystem::path& path) {
    if (path.empty()) return;
    HANDLE userToken = nullptr;
    bool impersonating = false;
    if (sessionId != 0xFFFFFFFF && WTSQueryUserToken(sessionId, &userToken) && userToken) {
        impersonating = ImpersonateLoggedOnUser(userToken) != FALSE;
        if (!impersonating) {
            CloseHandle(userToken);
            userToken = nullptr;
        }
    }
    struct RevertGuard {
        HANDLE token;
        ~RevertGuard() {
            if (!token) return;
            RevertToSelf();
            CloseHandle(token);
        }
    } revert{impersonating ? userToken : nullptr};

    if (HasReparsePointInPath(path.parent_path()) || HasReparsePointInPath(path)) return;
    DeleteFileW(path.c_str());
}

bool ReadUserStartWithWindows(const std::filesystem::path& settingsPath, bool fallbackValue) {
    if (settingsPath.empty()) return fallbackValue;
    if (HasReparsePointInPath(settingsPath.parent_path()) || HasReparsePointInPath(settingsPath)) {
        return fallbackValue;
    }

    HANDLE f = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 3; ++attempt) {
        f = CreateFileW(settingsPath.c_str(), GENERIC_READ,
                        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
                        FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
        if (f != INVALID_HANDLE_VALUE) break;
        const DWORD err = GetLastError();
        // "We could not read the user's choice" must not be reported as "the user chose yes", which
        // is what this branch used to do: after a user turned autostart off, a settings.json that
        // went missing (profile reset, cleanup tool, a failed write) re-enabled it and the service
        // relaunched the Streamer against their last explicit choice. Same answer as the size and
        // parse failures below - respect the last value we did manage to read.
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return fallbackValue;
        if (err != ERROR_SHARING_VIOLATION && err != ERROR_ACCESS_DENIED) return fallbackValue;
        Sleep(10);
    }
    if (f == INVALID_HANDLE_VALUE) return fallbackValue;

    BY_HANDLE_FILE_INFORMATION bhfi{};
    if (!GetFileInformationByHandle(f, &bhfi) ||
        (bhfi.dwFileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY))) {
        CloseHandle(f);
        return fallbackValue;
    }

    constexpr ULONGLONG kMaxSettingsBytes = 1024ull * 1024ull;
    const ULONGLONG fileSize = (ULONGLONG(bhfi.nFileSizeHigh) << 32) | bhfi.nFileSizeLow;
    if (fileSize == 0 || fileSize > kMaxSettingsBytes) {
        CloseHandle(f);
        return fallbackValue;
    }

    std::string content(size_t(fileSize), '\0');
    size_t totalRead = 0;
    while (totalRead < content.size()) {
        DWORD chunk = 0;
        if (!ReadFile(f, content.data() + totalRead, DWORD(content.size() - totalRead), &chunk, nullptr)) {
            CloseHandle(f);
            return fallbackValue;
        }
        if (chunk == 0) break;
        totalRead += chunk;
    }
    CloseHandle(f);
    content.resize(totalRead);
    return rc_ipc::ParseStartWithWindowsJson(content, true);
}

bool HasStreamerProcessInSession(DWORD sessionId) {
    if (sessionId == 0xFFFFFFFF) return false;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return false;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof(pe);
    bool found = false;
    for (BOOL more = Process32FirstW(snap, &pe); more && !found; more = Process32NextW(snap, &pe)) {
        if (_wcsicmp(pe.szExeFile, L"RinCast Streamer.exe") != 0) continue;
        DWORD pidSession = 0xFFFFFFFF;
        if (ProcessIdToSessionId(pe.th32ProcessID, &pidSession) && pidSession == sessionId) {
            found = true;
        }
    }
    CloseHandle(snap);
    return found;
}

bool LaunchCaptureHostInSession(DWORD sessionId, HANDLE jobObject, const std::wstring& pipeName,
                                const std::wstring& nonceHex, const std::wstring& userSid, HANDLE& outProcess,
                                DWORD& outPid) {
    outProcess = nullptr;
    outPid = 0;
    if (!jobObject) return false;
    const std::filesystem::path dir = ExeDir();
    const std::filesystem::path exe = dir / L"RinCast Capture.exe";
    if (!std::filesystem::exists(exe)) return false;

    HANDLE selfToken = nullptr;
    if (!OpenProcessToken(GetCurrentProcess(),
                          TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT |
                              TOKEN_ADJUST_SESSIONID,
                          &selfToken)) {
        return false;
    }

    HANDLE childToken = nullptr;
    const BOOL dupOk = DuplicateTokenEx(selfToken, MAXIMUM_ALLOWED, nullptr, SecurityIdentification, TokenPrimary,
                                        &childToken);
    CloseHandle(selfToken);
    if (!dupOk || !childToken) return false;

    if (!SetTokenInformation(childToken, TokenSessionId, &sessionId, sizeof(sessionId))) {
        CloseHandle(childToken);
        return false;
    }

    LPVOID env = nullptr;
    CreateEnvironmentBlock(&env, childToken, FALSE);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    wchar_t desktop[] = L"winsta0\\default";
    si.lpDesktop = desktop;

    std::wstring cmdLine = L"\"" + exe.wstring() + L"\" --capture-host --pipe " + pipeName + L" --nonce " + nonceHex +
                           L" --user-sid " + userSid;
    PROCESS_INFORMATION pi{};
    const DWORD flags = CREATE_NO_WINDOW | CREATE_SUSPENDED | (env ? CREATE_UNICODE_ENVIRONMENT : 0);
    const BOOL ok = CreateProcessAsUserW(childToken, exe.c_str(), cmdLine.data(), nullptr, nullptr, FALSE, flags, env,
                                         dir.c_str(), &si, &pi);

    if (env) DestroyEnvironmentBlock(env);
    CloseHandle(childToken);
    if (!ok) return false;

    if (jobObject && !AssignProcessToJobObject(jobObject, pi.hProcess)) {
        const DWORD err = GetLastError();
        wchar_t msg[160]{};
        swprintf_s(msg, L"[ERROR] RinCastService: AssignProcessToJobObject failed for RinCast Capture (err=%lu)\n",
                   err);
        OutputDebugStringW(msg);
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return false;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    outProcess = pi.hProcess;
    outPid = pi.dwProcessId;
    return true;
}

bool LaunchUserStreamerInSession(DWORD sessionId, HANDLE jobObject, HANDLE& outProcess) {
    outProcess = nullptr;
    if (!jobObject) return false;
    const std::filesystem::path dir = ExeDir();
    const std::filesystem::path exe = dir / L"RinCast Streamer.exe";
    if (!std::filesystem::exists(exe)) return false;

    HANDLE userToken = nullptr;
    if (!WTSQueryUserToken(sessionId, &userToken) || !userToken) return false;

    HANDLE primaryToken = nullptr;
    const BOOL dupOk = DuplicateTokenEx(userToken, MAXIMUM_ALLOWED, nullptr, SecurityIdentification, TokenPrimary,
                                        &primaryToken);
    CloseHandle(userToken);
    if (!dupOk || !primaryToken) return false;

    LPVOID env = nullptr;
    CreateEnvironmentBlock(&env, primaryToken, FALSE);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    wchar_t desktop[] = L"winsta0\\default";
    si.lpDesktop = desktop;

    // Pipe name & nonce are passed via ACL-protected %LOCALAPPDATA%\RinCast\capture-pipe.json,
    // never on the command line.
    std::wstring cmdLine = L"\"" + exe.wstring() + L"\" --minimized --service-supervised";
    PROCESS_INFORMATION pi{};
    const DWORD flags = CREATE_SUSPENDED | (env ? CREATE_UNICODE_ENVIRONMENT : 0);
    const BOOL ok = CreateProcessAsUserW(primaryToken, exe.c_str(), cmdLine.data(), nullptr, nullptr, FALSE, flags, env,
                                         dir.c_str(), &si, &pi);

    if (env) DestroyEnvironmentBlock(env);
    CloseHandle(primaryToken);
    if (!ok) return false;

    if (jobObject && !AssignProcessToJobObject(jobObject, pi.hProcess)) {
        const DWORD err = GetLastError();
        wchar_t msg[160]{};
        swprintf_s(msg, L"[ERROR] RinCastService: AssignProcessToJobObject failed for RinCast Streamer (err=%lu)\n",
                   err);
        OutputDebugStringW(msg);
        TerminateProcess(pi.hProcess, 1);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return false;
    }
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    outProcess = pi.hProcess;
    return true;
}

void StopChildrenParallel(HANDLE& userProcess, HANDLE streamerStopEvent, HANDLE& captureProcess,
                          HANDLE captureStopEvent) {
    // Share one budget across both children, and keep the force-kill waits inside it. SCM's grace
    // is 30s and ServiceCtrlHandler reports a 28s waitHint; the force-kill waits used to sit after
    // the 18s deadline, giving a 22s worst case with only ~6s of margin at exactly the moment
    // (shutdown, logoff) when the disk and CPU are most contended.
    const ULONGLONG startMs = GetTickCount64();
    const ULONGLONG deadline = startMs + 16000;      // cooperative exit
    const ULONGLONG killDeadline = startMs + 20000;  // plus two TerminateProcess waits of <=2s

    // Ask Streamer to exit first so it can flush ReleaseAll() through CaptureHost before CaptureHost stops.
    if (userProcess && streamerStopEvent) {
        SetEvent(streamerStopEvent);
        const ULONGLONG drainDeadline = std::min<ULONGLONG>(deadline, GetTickCount64() + 4000);
        const ULONGLONG now = GetTickCount64();
        const DWORD waitMs = now < drainDeadline ? DWORD(drainDeadline - now) : 0;
        if (waitMs > 0 && WaitForSingleObject(userProcess, waitMs) == WAIT_OBJECT_0) {
            CloseHandle(userProcess);
            userProcess = nullptr;
        }
    }
    if (captureProcess && captureStopEvent) SetEvent(captureStopEvent);

    while (userProcess || captureProcess) {
        HANDLE waits[2]{};
        DWORD count = 0;
        if (userProcess) waits[count++] = userProcess;
        if (captureProcess) waits[count++] = captureProcess;
        const ULONGLONG now = GetTickCount64();
        const DWORD remain = now < deadline ? DWORD(deadline - now) : 0;
        if (remain == 0) break;
        const DWORD res = WaitForMultipleObjects(count, waits, FALSE, remain);
        if (res == WAIT_TIMEOUT || res == WAIT_FAILED) break;
        if (userProcess && WaitForSingleObject(userProcess, 0) == WAIT_OBJECT_0) {
            CloseHandle(userProcess);
            userProcess = nullptr;
        }
        if (captureProcess && WaitForSingleObject(captureProcess, 0) == WAIT_OBJECT_0) {
            CloseHandle(captureProcess);
            captureProcess = nullptr;
        }
    }

    auto forceKill = [&killDeadline](HANDLE& proc, const wchar_t* name) {
        if (!proc) return;
        wchar_t msg[160]{};
        swprintf_s(msg, L"[WARN] RinCastService: %ls did not exit in 16s; calling TerminateProcess\n", name);
        OutputDebugStringW(msg);
        TerminateProcess(proc, 0);
        const ULONGLONG nowMs = GetTickCount64();
        if (nowMs < killDeadline) {
            WaitForSingleObject(proc, DWORD(std::min<ULONGLONG>(2000, killDeadline - nowMs)));
        }
        CloseHandle(proc);
        proc = nullptr;
    };
    forceKill(userProcess, L"RinCast Streamer");
    forceKill(captureProcess, L"RinCast Capture");
    if (streamerStopEvent) ResetEvent(streamerStopEvent);
    if (captureStopEvent) ResetEvent(captureStopEvent);
}

void WINAPI ServiceMain(DWORD /*argc*/, LPWSTR* /*argv*/) {
    g_statusHandle = RegisterServiceCtrlHandlerExW(kServiceName, ServiceCtrlHandler, nullptr);
    if (!g_statusHandle) return;

    const bool comInit = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    ReportStatus(SERVICE_START_PENDING, NO_ERROR, 3000);

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    const DWORD stopEventErr = g_stopEvent ? NO_ERROR : GetLastError();
    g_sessionEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    const DWORD sessionEventErr = g_sessionEvent ? NO_ERROR : GetLastError();
    HANDLE captureStopEvent = CreateCaptureStopEvent();
    HANDLE streamerStopEvent = nullptr;  // Created per-user SID with explicit SDDL.
    DWORD jobErr = NO_ERROR;
    HANDLE jobObject = CreateChildJobObject(&jobErr);
    if (!jobObject) {
        OutputDebugStringW(L"[ERROR] RinCastService: child Job Object unavailable; stopping so SCM can recover\n");
    }
    if (!g_stopEvent || !g_sessionEvent || !jobObject) {
        // Every error was captured where it happened. Reading GetLastError() here instead reported
        // whatever CreateChildJobObject's logging and the OutputDebugStringW above left behind -
        // usually ERROR_SUCCESS, which the old ternary then turned into a meaningless
        // ERROR_GEN_FAILURE in the event log and in the SCM's view of why the service stopped.
        DWORD err = !g_stopEvent ? stopEventErr : (!g_sessionEvent ? sessionEventErr : jobErr);
        if (!err) err = ERROR_GEN_FAILURE;
        if (g_stopEvent) {
            CloseHandle(g_stopEvent);
            g_stopEvent = nullptr;
        }
        if (g_sessionEvent) {
            CloseHandle(g_sessionEvent);
            g_sessionEvent = nullptr;
        }
        if (jobObject) CloseHandle(jobObject);
        if (captureStopEvent) CloseHandle(captureStopEvent);
        if (comInit) CoUninitialize();
        ReportStatus(SERVICE_STOPPED, err);
        return;
    }
    if (captureStopEvent) ResetEvent(captureStopEvent);

    ReportStatus(SERVICE_RUNNING);

    HANDLE captureProcess = nullptr;
    DWORD capturePid = 0;
    DWORD activeSessionId = 0xFFFFFFFF;
    ULONGLONG captureStartMs = 0;
    DWORD captureBackoffMs = 1000;
    ULONGLONG nextCaptureAttemptMs = 0;

    HANDLE userProcess = nullptr;
    ULONGLONG userStartMs = 0;
    DWORD userBackoffMs = 1000;
    ULONGLONG nextUserAttemptMs = 0;

    std::wstring pipeName;
    std::wstring nonceHex;
    std::wstring activeUserSid;
    std::filesystem::path activePipeInfoPath;
    bool pipeInfoDirty = false;
    bool lastStartWithWindows = true;
    bool userQuitStreamer = false;
    // Not redeclared here on purpose: rc_ipc::kExitUserQuit in pc/common/service_protocol.h is the
    // single source of truth shared with the Streamer's `return` in RunStreamer(). Two copies of
    // the constant would let the service read a deliberate tray Quit as a crash and relaunch the
    // Streamer against the user's wishes, with nothing in the log to explain it.

    auto rotatePipeSecrets = [&] {
        pipeName = L"RinCast.Capture." + RandomHex16();
        nonceHex = RandomHex16();
    };

    while (WaitForSingleObject(g_stopEvent, 0) != WAIT_OBJECT_0) {
        const ULONGLONG nowMs = GetTickCount64();
        const DWORD activeSession = WTSGetActiveConsoleSessionId();
        std::wstring userSid;
        std::filesystem::path pipeInfoPath;
        const bool userLoggedIn = QueryConsoleUserInfo(activeSession, userSid, pipeInfoPath);

        const auto action = rc_ipc::EvaluateServiceSessionTransition(
            userLoggedIn, activeSession, userSid, activeSessionId, activeUserSid,
            captureProcess || userProcess || streamerStopEvent || !activePipeInfoPath.empty());
        if (action == rc_ipc::ServiceSessionAction::Teardown) {
            StopChildrenParallel(userProcess, streamerStopEvent, captureProcess, captureStopEvent);
            DeletePipeInfoFile(activeSessionId, activePipeInfoPath);
            if (streamerStopEvent) {
                CloseHandle(streamerStopEvent);
                streamerStopEvent = nullptr;
            }
            activeSessionId = 0xFFFFFFFF;
            capturePid = 0;
            activeUserSid.clear();
            activePipeInfoPath.clear();
            pipeInfoDirty = false;
            lastStartWithWindows = true;
            userQuitStreamer = false;
            pipeName.clear();
            nonceHex.clear();
            captureBackoffMs = userBackoffMs = 1000;
            nextCaptureAttemptMs = nextUserAttemptMs = 0;
        } else if (action == rc_ipc::ServiceSessionAction::SwitchSession) {
            StopChildrenParallel(userProcess, streamerStopEvent, captureProcess, captureStopEvent);
            // activeSessionId is still the outgoing session here, which is the one that owns
            // activePipeInfoPath - the token we need to impersonate for the delete.
            DeletePipeInfoFile(activeSessionId, activePipeInfoPath);
            if (streamerStopEvent) {
                CloseHandle(streamerStopEvent);
                streamerStopEvent = nullptr;
            }
            activeSessionId = activeSession;
            capturePid = 0;
            activeUserSid = userSid;
            activePipeInfoPath = pipeInfoPath;
            lastStartWithWindows = true;
            userQuitStreamer = false;
            streamerStopEvent = CreateUserStreamerStopEvent(activeUserSid);
            rotatePipeSecrets();
            // Write pipe secrets before launching Streamer so it configures CaptureHost
            // even if Capture's first launch attempt fails and retries later.
            pipeInfoDirty = !WritePipeInfoFile(activeSession, activePipeInfoPath, activeUserSid, pipeName, nonceHex, 0);
            if (pipeInfoDirty) {
                OutputDebugStringW(L"[WARN] RinCastService: initial WritePipeInfoFile failed\n");
            }
            captureBackoffMs = userBackoffMs = 1000;
            nextCaptureAttemptMs = nextUserAttemptMs = 0;
        }

        if (!captureProcess && userLoggedIn && nowMs >= nextCaptureAttemptMs) {
            if (pipeName.empty()) rotatePipeSecrets();
            if (LaunchCaptureHostInSession(activeSession, jobObject, pipeName, nonceHex, activeUserSid,
                                           captureProcess, capturePid)) {
                captureStartMs = nowMs;
                bool wrotePipeInfo =
                    WritePipeInfoFile(activeSession, activePipeInfoPath, activeUserSid, pipeName, nonceHex, capturePid);
                if (!wrotePipeInfo) {
                    Sleep(50);
                    wrotePipeInfo = WritePipeInfoFile(activeSession, activePipeInfoPath, activeUserSid, pipeName,
                                                      nonceHex, capturePid);
                }
                pipeInfoDirty = !wrotePipeInfo;
            } else {
                nextCaptureAttemptMs = nowMs + captureBackoffMs;
                captureBackoffMs = std::min<DWORD>(captureBackoffMs * 2, 15000);
            }
        }

        if (pipeInfoDirty && userLoggedIn && !pipeName.empty()) {
            if (WritePipeInfoFile(activeSession, activePipeInfoPath, activeUserSid, pipeName, nonceHex, capturePid)) {
                pipeInfoDirty = false;
            }
        }

        const std::filesystem::path activeSettingsPath =
            activePipeInfoPath.empty() ? std::filesystem::path{} : (activePipeInfoPath.parent_path() / L"settings.json");
        const bool startWithWindows =
            userLoggedIn ? ReadUserStartWithWindows(activeSettingsPath, lastStartWithWindows) : false;
        if (userLoggedIn) lastStartWithWindows = startWithWindows;

        if (!userProcess && userLoggedIn) {
            if (!startWithWindows || userQuitStreamer) {
                userBackoffMs = 1000;
                nextUserAttemptMs = 0;
            } else if (nowMs >= nextUserAttemptMs) {
                const bool existingStreamer = HasStreamerProcessInSession(activeSession);
                if (rc_ipc::ShouldAutoLaunchUserStreamer(userLoggedIn, userProcess != nullptr, startWithWindows,
                                                         existingStreamer)) {
                    if (LaunchUserStreamerInSession(activeSession, jobObject, userProcess)) {
                        userStartMs = nowMs;
                    } else {
                        nextUserAttemptMs = nowMs + userBackoffMs;
                        userBackoffMs = std::min<DWORD>(userBackoffMs * 2, 15000);
                    }
                } else {
                    userBackoffMs = 1000;
                    nextUserAttemptMs = 0;
                }
            }
        }

        HANDLE waits[4] = {g_stopEvent, g_sessionEvent, nullptr, nullptr};
        DWORD count = 2;
        DWORD capIdx = 0xFFFFFFFF, usrIdx = 0xFFFFFFFF;
        if (captureProcess) {
            capIdx = count;
            waits[count++] = captureProcess;
        }
        if (userProcess) {
            usrIdx = count;
            waits[count++] = userProcess;
        }
        DWORD waitMs = 2000;
        if (pipeInfoDirty && userLoggedIn) waitMs = std::min<DWORD>(waitMs, 250);
        if (!captureProcess && userLoggedIn && nextCaptureAttemptMs > nowMs)
            waitMs = std::min<DWORD>(waitMs, DWORD(nextCaptureAttemptMs - nowMs));
        if (!userProcess && userLoggedIn && startWithWindows && nextUserAttemptMs > nowMs)
            waitMs = std::min<DWORD>(waitMs, DWORD(nextUserAttemptMs - nowMs));

        const DWORD res = WaitForMultipleObjects(count, waits, FALSE, waitMs);
        if (res == WAIT_OBJECT_0) break;

        if (capIdx != 0xFFFFFFFF && res == WAIT_OBJECT_0 + capIdx) {
            CloseHandle(captureProcess);
            captureProcess = nullptr;
            capturePid = 0;
            // Rotate pipe name & nonce on restart so FILE_FLAG_FIRST_PIPE_INSTANCE cannot collide
            // with an old client handle still held by RinCast Streamer.
            pipeInfoDirty = false;
            pipeName.clear();
            nonceHex.clear();
            if (GetTickCount64() - captureStartMs > 30000) captureBackoffMs = 1000;
            nextCaptureAttemptMs = GetTickCount64() + captureBackoffMs;
            captureBackoffMs = std::min<DWORD>(captureBackoffMs * 2, 15000);
        } else if (usrIdx != 0xFFFFFFFF && res == WAIT_OBJECT_0 + usrIdx) {
            DWORD exitCode = 0;
            const bool gotExit = GetExitCodeProcess(userProcess, &exitCode) != FALSE;
            CloseHandle(userProcess);
            userProcess = nullptr;
            if (gotExit && exitCode == rc_ipc::kExitUserQuit) {
                userQuitStreamer = true;
                userBackoffMs = 1000;
                nextUserAttemptMs = 0;
                OutputDebugStringW(L"[INFO] RinCastService: user exited RinCast Streamer via tray Quit; suppressing auto-relaunch for this session\n");
            } else {
                // The exit code is the only evidence of why the Streamer went away, and 42 can also
                // come out of a crash, so record both this and the "we could not read it" case.
                wchar_t msg[160]{};
                swprintf_s(msg,
                           L"[WARN] RinCastService: RinCast Streamer exited (exitCode=%lu gotExit=%d); "
                           L"relaunching with backoff\n",
                           exitCode, int(gotExit));
                OutputDebugStringW(msg);
                if (GetTickCount64() - userStartMs > 30000) userBackoffMs = 1000;
                nextUserAttemptMs = GetTickCount64() + userBackoffMs;
                userBackoffMs = std::min<DWORD>(userBackoffMs * 2, 15000);
            }
        }
    }

    StopChildrenParallel(userProcess, streamerStopEvent, captureProcess, captureStopEvent);
    DeletePipeInfoFile(activeSessionId, activePipeInfoPath);
    if (jobObject) CloseHandle(jobObject);
    if (streamerStopEvent) CloseHandle(streamerStopEvent);
    if (captureStopEvent) CloseHandle(captureStopEvent);
    ReportStatus(SERVICE_STOPPED);
    if (g_sessionEvent) {
        CloseHandle(g_sessionEvent);
        g_sessionEvent = nullptr;
    }
    if (g_stopEvent) {
        CloseHandle(g_stopEvent);
        g_stopEvent = nullptr;
    }
    if (comInit) CoUninitialize();
}

int InstallService() {
    wchar_t exePath[MAX_PATH]{};
    if (!GetModuleFileNameW(nullptr, exePath, MAX_PATH)) return 1;
    const std::wstring binPath = std::wstring(L"\"") + exePath + L"\"";

    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CREATE_SERVICE);
    if (!scm) return 1;

    SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_CHANGE_CONFIG | SERVICE_START);
    if (svc) {
        if (!ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                                  binPath.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr, kDisplayName)) {
            CloseServiceHandle(svc);
            CloseServiceHandle(scm);
            return 1;
        }
    } else if (GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST) {
        svc = CreateServiceW(scm, kServiceName, kDisplayName, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                             SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, binPath.c_str(), nullptr, nullptr, nullptr,
                             nullptr, nullptr);
    } else {
        CloseServiceHandle(scm);
        return 1;
    }
    if (!svc) {
        CloseServiceHandle(scm);
        return 1;
    }

    bool ok = true;

    SERVICE_DESCRIPTIONW desc{};
    desc.lpDescription = const_cast<LPWSTR>(kDescription);
    ok = (ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc) != FALSE) && ok;

    // Autostart must be ready right after logon. With SCM delayed-autostart the service (and the
    // user Streamer it supervises) only came up 2-3 minutes into the session, which users
    // experienced as "start with Windows is broken". The service idles cheaply until a user
    // session appears, so register as plain AUTO_START - and set the flag explicitly to FALSE so
    // upgrading an older install that registered TRUE flips it back.
    SERVICE_DELAYED_AUTO_START_INFO delayed{};
    delayed.fDelayedAutostart = FALSE;
    ok = (ChangeServiceConfig2W(svc, SERVICE_CONFIG_DELAYED_AUTO_START_INFO, &delayed) != FALSE) && ok;

    // SCM repeats the last action once cActions is exhausted, so a 10s third entry really meant
    // "restart every 10 seconds for the next 24 hours". The failure that lands here most often is
    // CreateChildJobObject returning nothing, i.e. handle or memory exhaustion - and retrying that
    // six times a minute makes the pressure worse instead of better. The third restart now waits 60s
    // and the counter resets after an hour, so a genuinely transient failure still recovers quickly.
    SC_ACTION actions[3] = {
        {SC_ACTION_RESTART, 3000},
        {SC_ACTION_RESTART, 15000},
        {SC_ACTION_RESTART, 60000},
    };
    SERVICE_FAILURE_ACTIONSW failure{};
    failure.dwResetPeriod = 3600;
    failure.cActions = 3;
    failure.lpsaActions = actions;
    ok = (ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &failure) != FALSE) && ok;

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return ok ? 0 : 1;
}

int ControlExistingService(bool start) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return 1;
    SC_HANDLE svc = OpenServiceW(scm, kServiceName, SERVICE_START | SERVICE_STOP | SERVICE_QUERY_STATUS);
    if (!svc) {
        CloseServiceHandle(scm);
        return 1;
    }
    int rc = 0;
    if (start) {
        if (!StartServiceW(svc, 0, nullptr) && GetLastError() != ERROR_SERVICE_ALREADY_RUNNING) rc = 1;
    } else {
        SERVICE_STATUS st{};
        ControlService(svc, SERVICE_CONTROL_STOP, &st);
        for (int i = 0; i < 190; ++i) {
            if (!QueryServiceStatus(svc, &st) || st.dwCurrentState == SERVICE_STOPPED) break;
            Sleep(150);
        }
        if (st.dwCurrentState != SERVICE_STOPPED) rc = 1;
    }
    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return rc;
}

int UninstallService() {
    ControlExistingService(false);
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return 1;
    SC_HANDLE svc = OpenServiceW(scm, kServiceName, DELETE);
    int rc = 0;
    if (svc) {
        if (!DeleteService(svc) && GetLastError() != ERROR_SERVICE_MARKED_FOR_DELETE) rc = 1;
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    return rc;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
    // r34 RI-08: restrict DLL search to app dir + System32 before any further load.
    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_APPLICATION_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (argc >= 2) {
        if (_wcsicmp(argv[1], L"--install") == 0) return InstallService();
        if (_wcsicmp(argv[1], L"--uninstall") == 0) return UninstallService();
        if (_wcsicmp(argv[1], L"--start") == 0) return ControlExistingService(true);
        if (_wcsicmp(argv[1], L"--stop") == 0) return ControlExistingService(false);
    }

    SERVICE_TABLE_ENTRYW table[] = {
        {const_cast<LPWSTR>(kServiceName), ServiceMain},
        {nullptr, nullptr},
    };
    if (!StartServiceCtrlDispatcherW(table)) return 1;
    return 0;
}
