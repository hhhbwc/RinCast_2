// RinCast Windows Service (LocalSystem):
// Supervises "RinCast Streamer.exe --service-child" inside the active console session
// so RinCast can stream and accept input on the Windows lock screen and UAC prompts.
#include <windows.h>
#include <userenv.h>
#include <wtsapi32.h>

#include <algorithm>
#include <filesystem>
#include <string>

namespace {

constexpr const wchar_t* kServiceName = L"RinCastService";
constexpr const wchar_t* kDisplayName = L"RinCast Streaming Service";
constexpr const wchar_t* kDescription =
    L"Runs RinCast Streamer in the active console session so lock screen and UAC prompts remain streamable.";
constexpr const wchar_t* kStopEventName = L"Global\\RinCast.Service.Stop";

SERVICE_STATUS_HANDLE g_statusHandle = nullptr;
SERVICE_STATUS g_status{};
HANDLE g_stopEvent = nullptr;
HANDLE g_sessionEvent = nullptr;

std::filesystem::path ExeDir() {
    wchar_t buf[MAX_PATH]{};
    GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return std::filesystem::path(buf).parent_path();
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
            ReportStatus(SERVICE_STOP_PENDING, NO_ERROR, 5000);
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

bool HasLoggedInConsoleUser(DWORD sessionId) {
    if (sessionId == 0xFFFFFFFF) return false;
    HANDLE userToken = nullptr;
    if (!WTSQueryUserToken(sessionId, &userToken) || !userToken) return false;
    CloseHandle(userToken);
    return true;
}

bool LaunchSystemBinaryInSession(const wchar_t* exeName, const wchar_t* extraArgs, DWORD sessionId, HANDLE jobObject,
                                 HANDLE& outProcess) {
    outProcess = nullptr;
    const std::filesystem::path dir = ExeDir();
    const std::filesystem::path exe = dir / exeName;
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

    std::wstring cmdLine = L"\"" + exe.wstring() + L"\" " + extraArgs;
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

    // Build the logged-in user's real environment block so %LOCALAPPDATA% / %USERPROFILE%
    // and openvrpaths.vrpath resolve to the actual user profile.
    LPVOID env = nullptr;
    CreateEnvironmentBlock(&env, primaryToken, FALSE);

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    wchar_t desktop[] = L"winsta0\\default";
    si.lpDesktop = desktop;

    std::wstring cmdLine = L"\"" + exe.wstring() + L"\" --minimized";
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

void RunOneTimeMigration(DWORD sessionId, HANDLE jobObject) {
    HANDLE proc = nullptr;
    if (LaunchSystemBinaryInSession(L"RinCast Streamer.exe", L"--migrate-data", sessionId, jobObject, proc)) {
        WaitForSingleObject(proc, 10000);
        CloseHandle(proc);
    }
}

void StopChild(HANDLE& childProcess, HANDLE childStopEvent) {
    if (!childProcess) return;
    if (childStopEvent) SetEvent(childStopEvent);
    if (WaitForSingleObject(childProcess, 15000) == WAIT_TIMEOUT) {
        TerminateProcess(childProcess, 0);
        WaitForSingleObject(childProcess, 2000);
    }
    CloseHandle(childProcess);
    childProcess = nullptr;
    if (childStopEvent) ResetEvent(childStopEvent);
}

void WINAPI ServiceMain(DWORD /*argc*/, LPWSTR* /*argv*/) {
    g_statusHandle = RegisterServiceCtrlHandlerExW(kServiceName, ServiceCtrlHandler, nullptr);
    if (!g_statusHandle) return;

    ReportStatus(SERVICE_START_PENDING, NO_ERROR, 3000);

    g_stopEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    g_sessionEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    HANDLE childStopEvent = CreateEventW(nullptr, TRUE, FALSE, kStopEventName);
    HANDLE jobObject = CreateChildJobObject();
    if (!g_stopEvent || !g_sessionEvent) {
        if (jobObject) CloseHandle(jobObject);
        ReportStatus(SERVICE_STOPPED, GetLastError());
        return;
    }
    if (childStopEvent) ResetEvent(childStopEvent);

    ReportStatus(SERVICE_RUNNING);

    HANDLE captureProcess = nullptr;
    DWORD captureSession = 0xFFFFFFFF;
    HANDLE userProcess = nullptr;
    DWORD userSession = 0xFFFFFFFF;
    ULONGLONG userStartMs = 0;
    DWORD backoffMs = 1000;
    bool migrated = false;

    while (WaitForSingleObject(g_stopEvent, 0) != WAIT_OBJECT_0) {
        const DWORD activeSession = WTSGetActiveConsoleSessionId();
        const bool userLoggedIn = HasLoggedInConsoleUser(activeSession);

        if (userLoggedIn && !migrated) {
            RunOneTimeMigration(activeSession, jobObject);
            migrated = true;
        }

        // Keep headless LocalSystem capture/input host running in the active console session
        // (including on the lock screen / UAC desktop).
        if (captureProcess && activeSession != 0xFFFFFFFF && activeSession != captureSession) {
            StopChild(captureProcess, childStopEvent);
            captureSession = 0xFFFFFFFF;
        }
        if (!captureProcess && activeSession != 0xFFFFFFFF) {
            if (LaunchSystemBinaryInSession(L"RinCast Capture.exe", L"--capture-host", activeSession, jobObject,
                                            captureProcess)) {
                captureSession = activeSession;
            }
        }

        // Keep user-context RinCast Streamer running under the logged-in user's real token.
        if (userProcess && activeSession != 0xFFFFFFFF && activeSession != userSession) {
            StopChild(userProcess, childStopEvent);
            userSession = 0xFFFFFFFF;
            backoffMs = 1000;
        }
        if (!userProcess && userLoggedIn) {
            if (LaunchUserStreamerInSession(activeSession, jobObject, userProcess)) {
                userSession = activeSession;
                userStartMs = GetTickCount64();
            } else {
                HANDLE waits[2] = {g_stopEvent, g_sessionEvent};
                WaitForMultipleObjects(2, waits, FALSE, backoffMs);
                backoffMs = std::min<DWORD>(backoffMs * 2, 15000);
                continue;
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
        const DWORD res = WaitForMultipleObjects(count, waits, FALSE, 2000);
        if (res == WAIT_OBJECT_0) break;
        if (capIdx != 0xFFFFFFFF && res == WAIT_OBJECT_0 + capIdx) {
            CloseHandle(captureProcess);
            captureProcess = nullptr;
            captureSession = 0xFFFFFFFF;
        } else if (usrIdx != 0xFFFFFFFF && res == WAIT_OBJECT_0 + usrIdx) {
            CloseHandle(userProcess);
            userProcess = nullptr;
            userSession = 0xFFFFFFFF;
            const ULONGLONG ranMs = GetTickCount64() - userStartMs;
            if (ranMs > 30000) backoffMs = 1000;
            HANDLE retryWaits[2] = {g_stopEvent, g_sessionEvent};
            WaitForMultipleObjects(2, retryWaits, FALSE, backoffMs);
            backoffMs = std::min<DWORD>(backoffMs * 2, 15000);
        }
    }

    StopChild(userProcess, childStopEvent);
    StopChild(captureProcess, childStopEvent);
    if (jobObject) CloseHandle(jobObject);
    if (childStopEvent) CloseHandle(childStopEvent);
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
        for (int i = 0; i < 40; ++i) {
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
