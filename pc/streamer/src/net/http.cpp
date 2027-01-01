#include "http.h"

#include <winhttp.h>

#include <chrono>

#pragma comment(lib, "winhttp.lib")

namespace rcs {

json HttpResponse::Json() const {
    if (body.empty()) return json::object();
    try {
        return json::parse(body);
    } catch (...) {
        return json::object();
    }
}

HttpResponse HttpRequest(const std::string& method, const std::string& url, const std::string& body,
                         const std::string& bearer, int timeoutMs, const std::string& extraHeaders) {
    HttpResponse res;
    if (!IsValidHttpToken(method) || HasHeaderInjection(bearer) || !IsSafeHttpUrl(url)) return res;
    std::wstring wurl = Widen(url);
    URL_COMPONENTS uc{sizeof(uc)};
    wchar_t host[256] = {}, path[2048] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = 256;
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = 2048;
    wchar_t extra[1024] = {};
    uc.lpszExtraInfo = extra;
    uc.dwExtraInfoLength = 1024;
    if (!WinHttpCrackUrl(wurl.c_str(), 0, 0, &uc)) return res;
    if ((uc.nScheme != INTERNET_SCHEME_HTTP && uc.nScheme != INTERNET_SCHEME_HTTPS) || host[0] == L'\0') return res;
    const bool https = uc.nScheme == INTERNET_SCHEME_HTTPS;
    const int safeTimeout = ClampHttpTimeoutMs(timeoutMs);

    HINTERNET session = WinHttpOpen(L"RinCast-Streamer/1.0",
                                    extraHeaders.empty() ? WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY : WINHTTP_ACCESS_TYPE_NO_PROXY,
                                    WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!session) return res;
    WinHttpSetTimeouts(session, safeTimeout, safeTimeout, safeTimeout, safeTimeout);
    HINTERNET connect = WinHttpConnect(session, host, uc.nPort, 0);
    HINTERNET request = nullptr;
    if (connect) {
        const std::wstring fullPath = std::wstring(path) + extra;
        request = WinHttpOpenRequest(connect, Widen(method).c_str(), fullPath.c_str(), nullptr, WINHTTP_NO_REFERER,
                                     WINHTTP_DEFAULT_ACCEPT_TYPES, https ? WINHTTP_FLAG_SECURE : 0);
    }
    if (request) {
        // Never follow HTTP redirects for bearer-authenticated cloud calls or LAN UPnP endpoints
        // so tokens cannot be leaked and SSDP/UPnP cannot redirect into loopback/metadata services.
        DWORD disableRedirects = WINHTTP_DISABLE_REDIRECTS;
        BOOL ok = WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE, &disableRedirects, sizeof(disableRedirects));
        std::wstring headers = extraHeaders.empty() ? std::wstring(L"Content-Type: application/json\r\nAccept: application/json\r\n")
                                                    : Widen(extraHeaders);
        if (!bearer.empty()) headers += L"Authorization: Bearer " + Widen(bearer) + L"\r\n";
        if (ok) ok = WinHttpSendRequest(request, headers.c_str(), DWORD(-1), body.empty() ? nullptr : (LPVOID)body.data(),
                                        DWORD(body.size()), DWORD(body.size()), 0);
        if (ok) ok = WinHttpReceiveResponse(request, nullptr);
        if (ok) {
            DWORD status = 0, size = sizeof(status);
            bool readError = !WinHttpQueryHeaders(request, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                                  nullptr, &status, &size, nullptr);
            res.status = int(status);
            const auto readDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(safeTimeout) * 2;
            while (!readError) {
                if (std::chrono::steady_clock::now() >= readDeadline) {
                    readError = true;
                    break;
                }
                DWORD avail = 0;
                if (!WinHttpQueryDataAvailable(request, &avail)) {
                    readError = true;
                    break;
                }
                if (avail == 0) break;
                if (res.body.size() >= kMaxHttpBodyBytes) {
                    // More data than the cap: report a failed read instead of returning a
                    // silently truncated body under the original 200 status.
                    readError = true;
                    break;
                }
                const size_t toRead = ClampHttpReadSize(res.body.size(), avail, kMaxHttpBodyBytes);
                if (toRead == 0) break;
                std::string chunk(toRead, '\0');
                DWORD read = 0;
                if (!WinHttpReadData(request, chunk.data(), DWORD(toRead), &read)) {
                    readError = true;
                    break;
                }
                if (read == 0) break;
                res.body.append(chunk.data(), read);
            }
            if (readError) {
                res.status = 0;
                res.body.clear();
            }
        }
        WinHttpCloseHandle(request);
    }
    if (connect) WinHttpCloseHandle(connect);
    WinHttpCloseHandle(session);
    return res;
}

}  // namespace rcs
