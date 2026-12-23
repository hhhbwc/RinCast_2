#include "cloud.h"

#include <algorithm>
#include <cstdint>

#include "../platform/jni_bridge.h"
#include "rc/platform.h"

namespace rv {

namespace {

// Reads a string field from a JSON object without throwing on missing or wrong-typed values.
// Prevents malformed cloud API responses from terminating background Cloud worker threads.
// Called by Cloud methods in cloud.cpp.
std::string JsonStr(const json& obj, const char* key, const std::string& fallback = {}) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    return (it != obj.end() && it->is_string()) ? it->get<std::string>() : fallback;
}

// Reads a 64-bit integer field from a JSON object without throwing on wrong-typed values.
// Prevents nlohmann::json::type_error crashes and unsigned->signed wraparound when numeric fields arrive malformed.
// Called by Cloud methods in cloud.cpp.
int64_t JsonInt64(const json& obj, const char* key, int64_t fallback = 0) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    if (it == obj.end() || it->is_boolean()) return fallback;
    if (it->is_number_unsigned()) {
        const uint64_t u = it->get<uint64_t>();
        return u > uint64_t(INT64_MAX) ? INT64_MAX : int64_t(u);
    }
    if (it->is_number_integer()) return it->get<int64_t>();
    return fallback;
}

// Reads a boolean field from a JSON object without throwing on wrong-typed values.
// Prevents nlohmann::json::type_error crashes when online/busy flags are malformed.
// Called by Cloud::Run() in cloud.cpp.
bool JsonBool(const json& obj, const char* key, bool fallback = false) {
    if (!obj.is_object()) return fallback;
    const auto it = obj.find(key);
    return (it != obj.end() && it->is_boolean()) ? it->get<bool>() : fallback;
}

// Reads a nested JSON object field safely, returning an empty object when missing or wrong-typed.
// Prevents operator[] / value() type_error exceptions on malformed user or rendezvous payloads.
// Called by Cloud methods in cloud.cpp.
json JsonObj(const json& obj, const char* key) {
    if (!obj.is_object()) return json::object();
    const auto it = obj.find(key);
    return (it != obj.end() && it->is_object()) ? *it : json::object();
}

// Reads a JSON array field safely, returning an empty array when missing or wrong-typed.
// Prevents iteration exceptions when pcs or pcLocalAddrs arrives as null or scalar.
// Called by Cloud::Run()/Connect() in cloud.cpp.
json JsonArr(const json& obj, const char* key) {
    if (!obj.is_object()) return json::array();
    const auto it = obj.find(key);
    return (it != obj.end() && it->is_array()) ? *it : json::array();
}

}  // namespace

void Cloud::Start(const std::string& serverUrl, const std::string& refreshToken, const std::string& userName,
                  std::function<void(const std::string&, const std::string&)> persist) {
    std::lock_guard lifecycleLock(m_lifecycleMutex);
    StopLocked();
    {
        std::lock_guard lock(m_mutex);
        m_server = serverUrl;
        m_refresh = refreshToken;
        m_access.clear();
        m_accessExpiry = 0;
        m_userName = userName;
        m_userCode.clear();
        m_verificationUrl.clear();
        m_deviceCode.clear();
        m_error.clear();
        m_pcs.clear();
        m_pollInterval = 3;
        m_codeExpiry = 0;
        m_persist = std::move(persist);
    }
    m_signInRequested = false;
    m_refreshNow = false;
    {
        std::lock_guard lock(m_requestMutex);
        m_stopping = false;
    }
    m_state = refreshToken.empty() ? SignInState::SignedOut : SignInState::SignedIn;
    m_running = true;
    try {
        m_thread = std::thread([this] { Run(); });
        m_requestThread = std::thread([this] { RequestLoop(); });
    } catch (...) {
        StopLocked();
        throw;
    }
}

void Cloud::Stop() {
    std::lock_guard lifecycleLock(m_lifecycleMutex);
    StopLocked();
}

void Cloud::StopLocked() {
    m_running = false;
    {
        std::lock_guard lock(m_requestMutex);
        m_stopping = true;
        m_requests.clear();
    }
    m_requestCv.notify_all();
    if (m_thread.joinable()) m_thread.join();
    if (m_requestThread.joinable()) m_requestThread.join();
}

void Cloud::EnqueueRequest(Request request) {
    {
        std::lock_guard lock(m_requestMutex);
        if (m_stopping || !m_running) return;
        m_requests.push_back(std::move(request));
    }
    m_requestCv.notify_one();
}

void Cloud::RequestLoop() {
    while (true) {
        Request request;
        {
            std::unique_lock lock(m_requestMutex);
            m_requestCv.wait(lock, [this] { return m_stopping || !m_requests.empty(); });
            if (m_stopping) return;
            request = std::move(m_requests.front());
            m_requests.pop_front();
        }
        if (request) request();
    }
}

void Cloud::SetServer(const std::string& url) {
    std::lock_guard lock(m_mutex);
    m_server = url;
}

std::string Cloud::UserCode() {
    std::lock_guard lock(m_mutex);
    return m_userCode;
}
std::string Cloud::VerificationUrl() {
    std::lock_guard lock(m_mutex);
    return m_verificationUrl;
}
std::string Cloud::UserName() {
    std::lock_guard lock(m_mutex);
    return m_userName;
}
std::string Cloud::Error() {
    std::lock_guard lock(m_mutex);
    return m_error;
}
std::vector<CloudPc> Cloud::Pcs() {
    std::lock_guard lock(m_mutex);
    return m_pcs;
}

void Cloud::BeginSignIn() {
    std::lock_guard lock(m_mutex);
    m_deviceCode.clear();
    m_userCode.clear();
    m_verificationUrl.clear();
    m_error.clear();
    m_codeExpiry = 0;
    m_state = SignInState::RequestingCode;
    m_signInRequested = true;
}

void Cloud::CancelSignIn() {
    m_signInRequested = false;
    std::lock_guard lock(m_mutex);
    m_deviceCode.clear();
    m_userCode.clear();
    m_verificationUrl.clear();
    m_error.clear();
    m_codeExpiry = 0;
    m_state = m_refresh.empty() ? SignInState::SignedOut : SignInState::SignedIn;
}

void Cloud::SignOut() {
    m_signInRequested = false;
    std::unique_lock refreshLock(m_refreshMutex, std::try_to_lock);
    std::string refresh;
    std::function<void(const std::string&, const std::string&)> persist;
    {
        std::lock_guard lock(m_mutex);
        refresh = m_refresh;
        persist = m_persist;
        m_refresh.clear();
        m_access.clear();
        m_accessExpiry = 0;
        m_userName.clear();
        m_pcs.clear();
        m_deviceCode.clear();
        m_userCode.clear();
        m_verificationUrl.clear();
        m_error.clear();
        m_codeExpiry = 0;
        m_state = SignInState::SignedOut;
    }
    if (refreshLock.owns_lock()) {
        if (persist && m_running) persist("", "");
        refreshLock.unlock();
    } else if (persist && m_running) {
        // EnsureAccess() holds m_refreshMutex across a blocking HTTP refresh; never stall the
        // UI/render thread waiting for it. Serialize the disk clear on m_requestThread instead.
        EnqueueRequest([this, persist] {
            std::lock_guard deferredRefreshLock(m_refreshMutex);
            bool stillSignedOut = false;
            {
                std::lock_guard lock(m_mutex);
                stillSignedOut = m_refresh.empty() && m_state != SignInState::SignedIn;
            }
            if (stillSignedOut && m_running) persist("", "");
        });
    }
    if (!refresh.empty()) EnqueueRequest([this, refresh] { Api("POST", "/auth/logout", json{{"refreshToken", refresh}}); });
}

json Cloud::Api(const std::string& method, const std::string& path, const json& body, int* status, int timeoutMs) {
    std::string server, access;
    {
        std::lock_guard lock(m_mutex);
        server = m_server;
        access = m_access;
    }
    while (!server.empty() && server.back() == '/') server.pop_back();
    if (server.empty()) {
        if (status) *status = 0;
        return json::object();
    }
    std::string payload;
    if (!body.is_null()) {
        try {
            payload = body.dump(-1, ' ', false, json::error_handler_t::replace);
        } catch (...) {
            if (status) *status = 0;
            return json::object();
        }
    }
    const auto r = Platform::Http(method, server + "/api/v1" + path, payload, access, timeoutMs);
    if (status) *status = r.status;
    if (r.body.empty()) return json::object();
    try {
        json parsed = json::parse(r.body);
        return parsed.is_object() ? std::move(parsed) : json::object();
    } catch (...) {
        return json::object();
    }
}

void Cloud::ClearAccess() {
    std::lock_guard lock(m_mutex);
    m_access.clear();
    m_accessExpiry = 0;
}

bool Cloud::EnsureAccess(bool forceRefresh) {
    std::lock_guard refreshLock(m_refreshMutex);
    std::string refresh;
    {
        std::lock_guard lock(m_mutex);
        if (!forceRefresh && !m_access.empty() && rc::NowNs() < m_accessExpiry) return true;
        refresh = m_refresh;
    }
    if (refresh.empty()) return false;
    int status = 0;
    const json r = Api("POST", "/auth/refresh", json{{"refreshToken", refresh}}, &status);
    if (status == 401) {
        std::function<void(const std::string&, const std::string&)> persist;
        {
            std::lock_guard lock(m_mutex);
            if (m_refresh != refresh) return false;
            persist = m_persist;
            m_refresh.clear();
            m_access.clear();
            m_accessExpiry = 0;
            m_userName.clear();
            m_pcs.clear();
            m_deviceCode.clear();
            m_userCode.clear();
            m_verificationUrl.clear();
            m_codeExpiry = 0;
            m_error = "Your sign-in expired. Sign in again to reach PCs on other networks.";
            if (m_state == SignInState::SignedIn) m_state = SignInState::SignedOut;
        }
        if (persist && m_running) persist("", "");
        if (!refresh.empty())
            EnqueueRequest([this, refresh] { Api("POST", "/auth/logout", json{{"refreshToken", refresh}}); });
        return false;
    }
    if (status != 200) return false;
    const std::string access = JsonStr(r, "accessToken");
    if (access.empty()) {
        std::lock_guard lock(m_mutex);
        if (m_refresh == refresh) {
            m_access.clear();
            m_accessExpiry = 0;
        }
        return false;
    }
    std::string newRefresh, name;
    std::function<void(const std::string&, const std::string&)> persist;
    {
        std::lock_guard lock(m_mutex);
        if (m_refresh != refresh || m_state != SignInState::SignedIn) return false;
        m_access = access;
        const std::string nextRefresh = JsonStr(r, "refreshToken");
        if (!nextRefresh.empty()) m_refresh = nextRefresh;
        const int64_t windowSec = ComputeCloudAccessWindowSec(JsonInt64(r, "expiresIn", 3600));
        m_accessExpiry = rc::NowNs() + windowSec * 1'000'000'000LL;
        const json user = JsonObj(r, "user");
        const std::string nextName = JsonStr(user, "name");
        if (!nextName.empty()) m_userName = nextName;
        newRefresh = m_refresh;
        name = m_userName;
        persist = m_persist;
    }
    if (persist && m_running) persist(newRefresh, name);
    return true;
}

void Cloud::Run() {
    int64_t lastList = 0;
    bool hasListed = false;
    int64_t lastPoll = 0;
    bool hasPolled = false;
    while (m_running) {
        rc::SleepMs(200);
        if (!m_running) break;
        const int64_t now = rc::NowNs();

        if (m_signInRequested.exchange(false)) {
            int status = 0;
            const json r = Api("POST", "/device/code",
                               json{{"deviceId", Platform::DeviceId()}, {"deviceName", Platform::DeviceModel()},
                                    {"model", Platform::DeviceModel()}},
                               &status);
            std::lock_guard lock(m_mutex);
            if (m_state != SignInState::RequestingCode) continue;
            if (status == 200) {
                const std::string deviceCode = JsonStr(r, "deviceCode");
                const std::string userCode = JsonStr(r, "userCode");
                if (deviceCode.empty() || userCode.empty()) {
                    m_deviceCode.clear();
                    m_userCode.clear();
                    m_verificationUrl.clear();
                    m_error = "Sign-in is unavailable right now.";
                    m_state = SignInState::Error;
                    continue;
                }
                m_deviceCode = deviceCode;
                m_userCode = userCode;
                m_verificationUrl = JsonStr(r, "verificationUri");
                m_pollInterval = int(ClampCloudLifetimeSec(JsonInt64(r, "interval", 3), 2, 60));
                const int64_t codeSec = ClampCloudLifetimeSec(JsonInt64(r, "expiresIn", 600), 30, 86400);
                m_codeExpiry = rc::NowNs() + codeSec * 1'000'000'000LL;
                m_error.clear();
                m_state = SignInState::WaitingForApproval;
                hasPolled = false;
                lastPoll = 0;
            } else {
                m_deviceCode.clear();
                m_userCode.clear();
                m_verificationUrl.clear();
                m_error = status == 0 ? "Can't reach the RinCast server. Check your internet connection."
                                      : JsonStr(r, "message", "Sign-in is unavailable right now.");
                m_state = SignInState::Error;
            }
        }

        if (m_state == SignInState::WaitingForApproval &&
            (!hasPolled || now - lastPoll >= int64_t(m_pollInterval) * 1'000'000'000LL)) {
            hasPolled = true;
            lastPoll = now;
            std::string deviceCode;
            {
                std::lock_guard lock(m_mutex);
                if (m_state != SignInState::WaitingForApproval) continue;
                deviceCode = m_deviceCode;
                if (now > m_codeExpiry) {
                    m_deviceCode.clear();
                    m_userCode.clear();
                    m_verificationUrl.clear();
                    m_state = SignInState::Error;
                    m_error = "The code expired. Try again.";
                    continue;
                }
            }
            if (deviceCode.empty()) continue;
            int status = 0;
            const json r = Api("POST", "/device/token", json{{"deviceCode", deviceCode}}, &status);
            if (!m_running) break;
            if (status == 200) {
                const std::string access = JsonStr(r, "accessToken");
                if (access.empty()) {
                    std::lock_guard lock(m_mutex);
                    if (m_deviceCode == deviceCode && m_state == SignInState::WaitingForApproval) {
                        m_deviceCode.clear();
                        m_userCode.clear();
                        m_verificationUrl.clear();
                        m_error = "Sign-in response was missing an access token.";
                        m_state = SignInState::Error;
                    }
                    continue;
                }
                std::string refresh, name;
                std::function<void(const std::string&, const std::string&)> persist;
                bool committed = false;
                {
                    // Serialize device-flow token commit + persist() with SignOut()/EnsureAccess()
                    // (lock order: m_refreshMutex before m_mutex) so a concurrent SignOut cannot
                    // be overwritten on disk by stale credentials.
                    std::lock_guard refreshLock(m_refreshMutex);
                    {
                        std::lock_guard lock(m_mutex);
                        if (m_deviceCode == deviceCode && m_state == SignInState::WaitingForApproval) {
                            m_access = access;
                            m_refresh = JsonStr(r, "refreshToken");
                            const int64_t windowSec = ComputeCloudAccessWindowSec(JsonInt64(r, "expiresIn", 3600));
                            m_accessExpiry = rc::NowNs() + windowSec * 1'000'000'000LL;
                            const json user = JsonObj(r, "user");
                            m_userName = JsonStr(user, "name");
                            m_deviceCode.clear();
                            m_userCode.clear();
                            m_verificationUrl.clear();
                            m_error.clear();
                            refresh = m_refresh;
                            name = m_userName;
                            persist = m_persist;
                            m_state = SignInState::SignedIn;
                            committed = true;
                        }
                    }
                    if (committed && persist && m_running) persist(refresh, name);
                }
                if (committed) {
                    m_refreshNow = true;
                }
            } else if (JsonStr(r, "error") == "expired_token") {
                std::lock_guard lock(m_mutex);
                if (m_state == SignInState::WaitingForApproval && m_deviceCode == deviceCode) {
                    m_deviceCode.clear();
                    m_userCode.clear();
                    m_verificationUrl.clear();
                    m_state = SignInState::Error;
                    m_error = "The code expired. Try again.";
                }
            } else if (JsonStr(r, "error") == "slow_down") {
                m_pollInterval = std::min(m_pollInterval + 1, 60);
            }
        }

        if (m_state == SignInState::SignedIn &&
            (m_refreshNow.exchange(false) || !hasListed || now - lastList >= 15'000'000'000LL)) {
            hasListed = true;
            lastList = now;
            if (!EnsureAccess()) continue;
            int status = 0;
            json r = Api("GET", "/pcs", json(), &status);
            if (status == 401 && m_running && EnsureAccess(true)) {
                r = Api("GET", "/pcs", json(), &status);
            }
            if (status == 200) {
                std::vector<CloudPc> pcs;
                for (const auto& p : JsonArr(r, "pcs")) {
                    if (!p.is_object()) continue;
                    pcs.push_back({JsonStr(p, "id"), JsonStr(p, "name"), JsonStr(p, "gpu"), JsonBool(p, "online"),
                                   JsonBool(p, "busy")});
                }
                std::lock_guard lock(m_mutex);
                if (m_state == SignInState::SignedIn) m_pcs = std::move(pcs);
            }
        }
    }
}

void Cloud::Connect(const std::string& pcId, const std::string& pcName,
                    std::function<void(bool, ConnectTarget, std::string)> done) {
    EnqueueRequest([this, pcId, pcName, done] {
        if (!EnsureAccess()) {
            if (m_running && done) done(false, {}, "Sign in to connect to PCs on other networks.");
            return;
        }
        if (!m_running) return;
        int status = 0;
        json r = Api("POST", "/connect", json{{"pcId", pcId}}, &status, 20000);
        if (status == 401 && m_running && EnsureAccess(true)) {
            r = Api("POST", "/connect", json{{"pcId", pcId}}, &status, 20000);
        }
        if (!m_running) return;
        if (status != 200) {
            if (done)
                done(false, {},
                     status == 0 ? "Can't reach the RinCast server." : JsonStr(r, "message", "Couldn't connect."));
            return;
        }
        ConnectTarget t;
        t.name = JsonStr(r, "pcName", pcName);
        if (t.name.empty()) t.name = pcName;
        t.cloudSession = JsonStr(r, "sessionId");
        t.connectSecret = JsonStr(r, "connectSecret");
        t.sessionToken = JsonStr(r, "relayToken");
        if (t.cloudSession.empty() || t.connectSecret.empty()) {
            if (done) done(false, {}, "Invalid connection response from server.");
            return;
        }
        const json rv = JsonObj(r, "rendezvous");
        const std::string rvHost = JsonStr(rv, "host");
        const int64_t rvPort = JsonInt64(rv, "port", 0);
        // Every address the rendezvous host resolves to: registering over IPv4 and IPv6
        // lets the server tell the PC where we are reachable on both.
        if (!rvHost.empty() && rvPort > 0 && rvPort <= 65535)
            t.rendezvous = rc::NetAddress::ResolveAll(rvHost, uint16_t(rvPort));
        if (!m_running) return;
        if (t.rendezvous.empty()) {
            if (done) done(false, {}, "Can't reach the RinCast server's connection service.");
            return;
        }
        for (const auto& a : JsonArr(r, "pcLocalAddrs")) {
            rc::NetAddress addr;
            if (a.is_string() && rc::NetAddress::ParseLiteralEndpoint(a.get<std::string>(), addr))
                t.pcLocalAddrs.push_back(addr);
        }
        if (m_running && done) done(true, t, "");
    });
}

}  // namespace rv

