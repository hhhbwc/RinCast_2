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

HANDLE CreateChildJobObject() {
    HANDLE job = CreateJobObjectW(nullptr, nullptr);
    if (!job) return nullptr;
    JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
    info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
    if (!SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info))) {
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

// Creates Global\RinCast.Streamer.Stop with explicit SDDL granting SYNCHRONIZE | EVENT_MODIFY_STATE
// (0x00100002) to the specific logged-in user SID so medium-IL RinCast Streamer can open and wait on it.
HANDLE CreateUserStreamerStopEvent(const std::wstring& userSid) {
    const std::wstring sddl = L"D:(A;;GA;;;SY)(A;;GA;;;BA)(A;;0x00100002;;;" + userSid + L")";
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
bool WritePipeInfoFile(const std::filesystem::path& path, const std::wstring& userSid, const std::wstring& pipeName,
                       const std::wstring& nonceHex, DWORD capturePid) {
    if (path.empty() || userSid.empty()) return false;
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

void DeletePipeInfoFile(const std::filesystem::path& path) {
    if (path.empty()) return;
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
        if (err == ERROR_FILE_NOT_FOUND || err == ERROR_PATH_NOT_FOUND) return true;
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
        return true;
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

    if (jobObject) AssignProcessToJobObject(jobObject, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    outProcess = pi.hProcess;
    outPid = pi.dwProcessId;
    return true;
}

bool LaunchUserStreamerInSession(DWORD sessionId, HANDLE jobObject, HANDLE& outProcess) {
    outProcess = nullptr;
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

    if (jobObject) AssignProcessToJobObject(jobObject, pi.hProcess);
    ResumeThread(pi.hThread);
    CloseHandle(pi.hThread);
    outProcess = pi.hProcess;
    return true;
}

void StopChildrenParallel(HANDLE& userProcess, HANDLE streamerStopEvent, HANDLE& captureProcess,
                          HANDLE captureStopEvent) {
    if (userProcess && streamerStopEvent) SetEvent(streamerStopEvent);
    if (captureProcess && captureStopEvent) SetEvent(captureStopEvent);

    // Share a single 18s budget across both children so total service stop stays well under SCM's 30s grace.
    const ULONGLONG deadline = GetTickCount64() + 18000;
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

    auto forceKill = [](HANDLE& proc, const wchar_t* name) {
        if (!proc) return;
        wchar_t msg[160]{};
        swprintf_s(msg, L"[WARN] RinCastService: %ls did not exit in 18s; calling TerminateProcess\n", name);
        OutputDebugStringW(msg);
        TerminateProcess(proc, 0);
        WaitForSingleObject(proc, 2000);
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
    g_sessionEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE captureStopEvent = CreateEventW(nullptr, TRUE, FALSE, kCaptureStopEventName);
    HANDLE streamerStopEvent = nullptr;  // Created per-user SID with explicit SDDL.
    HANDLE jobObject = CreateChildJobObject();
    if (!g_stopEvent || !g_sessionEvent) {
        const DWORD err = GetLastError();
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
            DeletePipeInfoFile(activePipeInfoPath);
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
            pipeName.clear();
            nonceHex.clear();
            captureBackoffMs = userBackoffMs = 1000;
            nextCaptureAttemptMs = nextUserAttemptMs = 0;
        } else if (action == rc_ipc::ServiceSessionAction::SwitchSession) {
            StopChildrenParallel(userProcess, streamerStopEvent, captureProcess, captureStopEvent);
            DeletePipeInfoFile(activePipeInfoPath);
            if (streamerStopEvent) {
                CloseHandle(streamerStopEvent);
                streamerStopEvent = nullptr;
            }
            activeSessionId = activeSession;
            capturePid = 0;
            activeUserSid = userSid;
            activePipeInfoPath = pipeInfoPath;
            lastStartWithWindows = true;
            streamerStopEvent = CreateUserStreamerStopEvent(activeUserSid);
            rotatePipeSecrets();
            // Write pipe secrets before launching Streamer so it configures CaptureHost
            // even if Capture's first launch attempt fails and retries later.
            pipeInfoDirty = !WritePipeInfoFile(activePipeInfoPath, activeUserSid, pipeName, nonceHex, 0);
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
                bool wrotePipeInfo = WritePipeInfoFile(activePipeInfoPath, activeUserSid, pipeName, nonceHex, capturePid);
                if (!wrotePipeInfo) {
                    Sleep(50);
                    wrotePipeInfo = WritePipeInfoFile(activePipeInfoPath, activeUserSid, pipeName, nonceHex, capturePid);
                }
                pipeInfoDirty = !wrotePipeInfo;
            } else {
                nextCaptureAttemptMs = nowMs + captureBackoffMs;
                captureBackoffMs = std::min<DWORD>(captureBackoffMs * 2, 15000);
            }
        }

        if (pipeInfoDirty && userLoggedIn && !pipeName.empty()) {
            if (WritePipeInfoFile(activePipeInfoPath, activeUserSid, pipeName, nonceHex, capturePid)) {
                pipeInfoDirty = false;
            }
        }

        const std::filesystem::path activeSettingsPath =
            activePipeInfoPath.empty() ? std::filesystem::path{} : (activePipeInfoPath.parent_path() / L"settings.json");
        const bool startWithWindows =
            userLoggedIn ? ReadUserStartWithWindows(activeSettingsPath, lastStartWithWindows) : false;
        if (userLoggedIn) lastStartWithWindows = startWithWindows;

        if (!userProcess && userLoggedIn) {
            if (!startWithWindows) {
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
            CloseHandle(userProcess);
            userProcess = nullptr;
            if (GetTickCount64() - userStartMs > 30000) userBackoffMs = 1000;
            nextUserAttemptMs = GetTickCount64() + userBackoffMs;
            userBackoffMs = std::min<DWORD>(userBackoffMs * 2, 15000);
        }
    }

    StopChildrenParallel(userProcess, streamerStopEvent, captureProcess, captureStopEvent);
    DeletePipeInfoFile(activePipeInfoPath);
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
        ChangeServiceConfigW(svc, SERVICE_WIN32_OWN_PROCESS, SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
                             binPath.c_str(), nullptr, nullptr, nullptr, nullptr, nullptr, kDisplayName);
    } else {
        svc = CreateServiceW(scm, kServiceName, kDisplayName, SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
                             SERVICE_AUTO_START, SERVICE_ERROR_NORMAL, binPath.c_str(), nullptr, nullptr, nullptr,
                             nullptr, nullptr);
    }
    if (!svc) {
        CloseServiceHandle(scm);
        return 1;
    }

    SERVICE_DESCRIPTIONW desc{};
    desc.lpDescription = const_cast<LPWSTR>(kDescription);
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DESCRIPTION, &desc);

    SERVICE_DELAYED_AUTO_START_INFO delayed{};
    delayed.fDelayedAutostart = TRUE;
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_DELAYED_AUTO_START_INFO, &delayed);

    SC_ACTION actions[3] = {
        {SC_ACTION_RESTART, 3000},
        {SC_ACTION_RESTART, 5000},
        {SC_ACTION_RESTART, 10000},
    };
    SERVICE_FAILURE_ACTIONSW failure{};
    failure.dwResetPeriod = 86400;
    failure.cActions = 3;
    failure.lpsaActions = actions;
    ChangeServiceConfig2W(svc, SERVICE_CONFIG_FAILURE_ACTIONS, &failure);

    CloseServiceHandle(svc);
    CloseServiceHandle(scm);
    return 0;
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
