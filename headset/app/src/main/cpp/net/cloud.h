// RinCast account on the headset: sign in with a short code (device flow),
// list the account's PCs and request remote connections.
#pragma once

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "stream_client.h"

namespace rv {

// Clamps a server-provided lifetime in seconds into [minSec, maxSec].
// Prevents int64_t nanosecond multiplication overflow and negative-lifetime refresh storms.
// Called by Cloud::EnsureAccess()/Run() in cloud.cpp and unit-tested by rincast-headset-tests.
inline int64_t ClampCloudLifetimeSec(int64_t rawSec, int64_t minSec, int64_t maxSec) {
    return std::clamp(rawSec, minSec, maxSec);
}

// Computes the effective access-token validity window in seconds (clamped to >= 60 s after subtracting
// the 60 s early-refresh margin). Prevents expiresIn <= 60 from causing 0 s expiry refresh storms.
// Called by Cloud::EnsureAccess()/Run() in cloud.cpp and unit-tested by rincast-headset-tests.
inline int64_t ComputeCloudAccessWindowSec(int64_t rawExpiresInSec) {
    return ClampCloudLifetimeSec(rawExpiresInSec, 120, 31'536'000) - 60;
}

struct CloudPc {
    std::string id;
    std::string name;
    std::string gpu;
    bool online = false;
    bool busy = false;
};

class Cloud {
   public:
    enum class SignInState { SignedOut, RequestingCode, WaitingForApproval, SignedIn, Error };

    ~Cloud() { Stop(); }
    void Start(const std::string& serverUrl, const std::string& refreshToken, const std::string& userName,
               std::function<void(const std::string& refreshToken, const std::string& userName)> persist);
    void Stop();
    void SetServer(const std::string& url);

    void BeginSignIn();
    void CancelSignIn();
    void SignOut();
    void RefreshPcs() { m_refreshNow = true; }

    // Asynchronously requests a session; `done` gets a target or an error.
    void Connect(const std::string& pcId, const std::string& pcName,
                 std::function<void(bool ok, ConnectTarget target, std::string error)> done);

    SignInState State() const { return m_state; }
    std::string UserCode();
    std::string VerificationUrl();
    std::string UserName();
    std::string Error();
    std::vector<CloudPc> Pcs();

   private:
    using Request = std::function<void()>;

    void Run();
    void RequestLoop();
    void StopLocked();
    void EnqueueRequest(Request request);
    void PersistCurrentState(bool onlyIfSignedOut = false);
    bool EnsureAccess(bool forceRefresh = false);
    void ClearAccess();
    json Api(const std::string& method, const std::string& path, const json& body, int* status = nullptr,
             int timeoutMs = 15000);

    std::thread m_thread;
    std::thread m_requestThread;
    std::mutex m_lifecycleMutex;
    std::mutex m_refreshMutex;  // Always acquired before m_mutex; never nested with m_persistMutex.
    std::mutex m_persistMutex;  // Always acquired before m_mutex; never held across HTTP or nested with m_refreshMutex.
    std::mutex m_requestMutex;
    std::condition_variable m_requestCv;
    std::deque<Request> m_requests;
    bool m_stopping = true;
    std::atomic<bool> m_running{false};
    std::atomic<bool> m_refreshNow{true};
    std::atomic<bool> m_signInRequested{false};
    std::atomic<SignInState> m_state{SignInState::SignedOut};

    std::mutex m_mutex;
    std::string m_server;
    std::string m_refresh;
    std::string m_access;
    int64_t m_accessExpiry = 0;
    std::string m_userName;
    std::string m_userCode, m_verificationUrl, m_deviceCode, m_error;
    int64_t m_codeExpiry = 0;
    int m_pollInterval = 3;
    std::vector<CloudPc> m_pcs;
    std::function<void(const std::string&, const std::string&)> m_persist;
    bool m_pendingSignOutPersist = false;  // signed-out disk clear still queued on m_requestThread
};

}  // namespace rv
