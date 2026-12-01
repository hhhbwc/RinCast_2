// RinCast Windows Service (LocalSystem, Session 0):
// Supervises two processes inside a KILL_ON_JOB_CLOSE Job Object:
//   1. RinCast Capture.exe (LocalSystem, active console session): headless input/capture host
//      listening on an authenticated random-named local pipe restricted to SYSTEM/Admins/user SID.
//   2. RinCast Streamer.exe (logged-in user token via WTSQueryUserToken + CreateEnvironmentBlock):
//      UI, tray, WebView2, SteamVR, audio defaults, and user settings under %LOCALAPPDATA%\RinCast.
#include <windows.h>
#include <bcrypt.h>
#include <sddl.h>
#include <userenv.h>
#include <wtsapi32.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>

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
    BCryptGenRandom(nullptr, bytes, sizeof(bytes), BCRYPT_USE_SYSTEM_PREFERRED_RNG);
    wchar_t out[33]{};
    for (int i = 0; i < 16; ++i) swprintf_s(out + i * 2, 3, L"%02x", bytes[i]);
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
            ReportStatus(SERVICE_STOP_PENDING, NO_ERROR, 16000);
            if (g_stopEvent) SetEvent(g_stopEvent);
            return NO_ERROR;
        case SERVICE_CONTROL_SESSIONCHANGE:
            if (eventType == WTS_CONSOLE_CONNECT || eventType == WTS_SESSION_LOGON ||
                eventType == WTS_SESSION_LOGOFF || eventType == WTS_SESSION_UNLOCK) {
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

bool QueryConsoleUserSid(DWORD sessionId, std::wstring& outSid) {
    outSid.clear();
    if (sessionId == 0xFFFFFFFF) return false;
    HANDLE userToken = nullptr;
    if (!WTSQueryUserToken(sessionId, &userToken) || !userToken) return false;
    BYTE buf[SECURITY_MAX_SID_SIZE + sizeof(TOKEN_USER)]{};
    DWORD size = 0;
    const BOOL ok = GetTokenInformation(userToken, TokenUser, buf, sizeof(buf), &size);
    CloseHandle(userToken);
    if (!ok) return false;
    LPWSTR sidStr = nullptr;
    const auto* tu = reinterpret_cast<const TOKEN_USER*>(buf);
    if (!ConvertSidToStringSidW(tu->User.Sid, &sidStr) || !sidStr) return false;
    outSid = sidStr;
    LocalFree(sidStr);
    return !outSid.empty();
}

bool LaunchCaptureHostInSession(DWORD sessionId, HANDLE jobObject, const std::wstring& pipeName,
                                const std::wstring& nonceHex, const std::wstring& userSid, HANDLE& outProcess) {
    outProcess = nullptr;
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
    return true;
}

bool LaunchUserStreamerInSession(DWORD sessionId, HANDLE jobObject, const std::wstring& pipeName,
                                 const std::wstring& nonceHex, HANDLE& outProcess) {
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

    std::wstring cmdLine = L"\"" + exe.wstring() + L"\" --minimized --capture-pipe " + pipeName + L" --capture-nonce " +
                           nonceHex;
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

void StopChild(HANDLE& childProcess, HANDLE stopEvent) {
    if (!childProcess) return;
    if (stopEvent) SetEvent(stopEvent);
    if (WaitForSingleObject(childProcess, 15000) == WAIT_TIMEOUT) {
        TerminateProcess(childProcess, 0);
        WaitForSingleObject(childProcess, 2000);
    }
    CloseHandle(childProcess);
    childProcess = nullptr;
    if (stopEvent) ResetEvent(stopEvent);
}

void WINAPI ServiceMain(DWORD /*argc*/, LPWSTR* /*argv*/) {
    g_statusHandle = RegisterServiceCtrlHandlerExW(kServiceName, ServiceCtrlHandler, nullptr);
    if (!g_statusHandle) return;

    ReportStatus(SERVICE_START_PENDING, NO_ERROR, 3000);

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_sessionEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE captureStopEvent = CreateEventW(nullptr, TRUE, FALSE, kCaptureStopEventName);
    HANDLE streamerStopEvent = CreateEventW(nullptr, TRUE, FALSE, kStreamerStopEventName);
    HANDLE jobObject = CreateChildJobObject();
    if (!g_stopEvent || !g_sessionEvent) {
        if (jobObject) CloseHandle(jobObject);
        if (captureStopEvent) CloseHandle(captureStopEvent);
        if (streamerStopEvent) CloseHandle(streamerStopEvent);
        ReportStatus(SERVICE_STOPPED, GetLastError());
        return;
    }
    if (captureStopEvent) ResetEvent(captureStopEvent);
    if (streamerStopEvent) ResetEvent(streamerStopEvent);

    ReportStatus(SERVICE_RUNNING);

    HANDLE captureProcess = nullptr;
    DWORD captureSession = 0xFFFFFFFF;
    ULONGLONG captureStartMs = 0;
    DWORD captureBackoffMs = 1000;
    ULONGLONG nextCaptureAttemptMs = 0;

    HANDLE userProcess = nullptr;
    DWORD userSession = 0xFFFFFFFF;
    ULONGLONG userStartMs = 0;
    DWORD userBackoffMs = 1000;
    ULONGLONG nextUserAttemptMs = 0;

    std::wstring pipeName;
    std::wstring nonceHex;
    std::wstring activeUserSid;

    auto rotatePipeSecrets = [&] {
        pipeName = L"RinCast.Capture." + RandomHex16();
        nonceHex = RandomHex16();
    };

    while (WaitForSingleObject(g_stopEvent, 0) != WAIT_OBJECT_0) {
        const ULONGLONG nowMs = GetTickCount64();
        const DWORD activeSession = WTSGetActiveConsoleSessionId();
        std::wstring userSid;
        const bool userLoggedIn = QueryConsoleUserSid(activeSession, userSid);

        // Session or user changed: tear down both children with their dedicated stop events.
        if (userLoggedIn && (activeSession != captureSession || userSid != activeUserSid)) {
            if (userProcess) StopChild(userProcess, streamerStopEvent);
            if (captureProcess) StopChild(captureProcess, captureStopEvent);
            captureSession = userSession = 0xFFFFFFFF;
            activeUserSid = userSid;
            rotatePipeSecrets();
            captureBackoffMs = userBackoffMs = 1000;
            nextCaptureAttemptMs = nextUserAttemptMs = 0;
        }

        if (!captureProcess && userLoggedIn && nowMs >= nextCaptureAttemptMs) {
            if (pipeName.empty()) rotatePipeSecrets();
            if (LaunchCaptureHostInSession(activeSession, jobObject, pipeName, nonceHex, activeUserSid,
                                           captureProcess)) {
                captureSession = activeSession;
                captureStartMs = nowMs;
            } else {
                nextCaptureAttemptMs = nowMs + captureBackoffMs;
                captureBackoffMs = std::min<DWORD>(captureBackoffMs * 2, 15000);
            }
        }

        if (!userProcess && userLoggedIn && nowMs >= nextUserAttemptMs) {
            if (pipeName.empty()) rotatePipeSecrets();
            if (LaunchUserStreamerInSession(activeSession, jobObject, pipeName, nonceHex, userProcess)) {
                userSession = activeSession;
                userStartMs = nowMs;
            } else {
                nextUserAttemptMs = nowMs + userBackoffMs;
                userBackoffMs = std::min<DWORD>(userBackoffMs * 2, 15000);
            }
        }

        // Unified wait: monitors BOTH children without ever skipping capture monitoring on backoff.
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
        if (!captureProcess && userLoggedIn && nextCaptureAttemptMs > nowMs)
            waitMs = std::min<DWORD>(waitMs, DWORD(nextCaptureAttemptMs - nowMs));
        if (!userProcess && userLoggedIn && nextUserAttemptMs > nowMs)
            waitMs = std::min<DWORD>(waitMs, DWORD(nextUserAttemptMs - nowMs));

        const DWORD res = WaitForMultipleObjects(count, waits, FALSE, waitMs);
        if (res == WAIT_OBJECT_0) break;

        if (capIdx != 0xFFFFFFFF && res == WAIT_OBJECT_0 + capIdx) {
            CloseHandle(captureProcess);
            captureProcess = nullptr;
            captureSession = 0xFFFFFFFF;
            if (GetTickCount64() - captureStartMs > 30000) captureBackoffMs = 1000;
            nextCaptureAttemptMs = GetTickCount64() + captureBackoffMs;
            captureBackoffMs = std::min<DWORD>(captureBackoffMs * 2, 15000);
        } else if (usrIdx != 0xFFFFFFFF && res == WAIT_OBJECT_0 + usrIdx) {
            CloseHandle(userProcess);
            userProcess = nullptr;
            userSession = 0xFFFFFFFF;
            if (GetTickCount64() - userStartMs > 30000) userBackoffMs = 1000;
            nextUserAttemptMs = GetTickCount64() + userBackoffMs;
            userBackoffMs = std::min<DWORD>(userBackoffMs * 2, 15000);
        }
    }

    StopChild(userProcess, streamerStopEvent);
    StopChild(captureProcess, captureStopEvent);
    if (jobObject) CloseHandle(jobObject);
    if (streamerStopEvent) CloseHandle(streamerStopEvent);
    if (captureStopEvent) CloseHandle(captureStopEvent);
    if (g_sessionEvent) CloseHandle(g_sessionEvent);
    if (g_stopEvent) CloseHandle(g_stopEvent);
    ReportStatus(SERVICE_STOPPED);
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
        for (int i = 0; i < 100; ++i) {
            if (!QueryServiceStatus(svc, &st) || st.dwCurrentState == SERVICE_STOPPED) break;
            Sleep(150);
        }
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
