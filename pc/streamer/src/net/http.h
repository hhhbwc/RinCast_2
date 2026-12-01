// Small WinHTTP wrapper used for the RinCast account API and router UPnP control.
#pragma once

#include <algorithm>
#include <cstddef>
#include <string>

#include "../util.h"

namespace rcs {

inline constexpr size_t kMaxHttpBodyBytes = 4u << 20;

// Checks that an HTTP method string is a non-empty RFC 7230 token without whitespace or control chars.
// Prevents malformed methods or CRLF injection from reaching WinHttpOpenRequest.
// Called by HttpRequest() in http.cpp and unit-tested by rincast-streamer-tests.
inline bool IsValidHttpToken(const std::string& s) {
    if (s.empty() || s.size() > 32) return false;
    for (unsigned char c : s) {
        if (c <= 0x20 || c >= 0x7F || c == '(' || c == ')' || c == '<' || c == '>' || c == '@' || c == ',' ||
            c == ';' || c == ':' || c == '\\' || c == '"' || c == '/' || c == '[' || c == ']' || c == '?' ||
            c == '=' || c == '{' || c == '}')
            return false;
    }
    return true;
}

// Returns true if a header value contains CR, LF, or NUL bytes.
// Prevents bearer tokens or caller-supplied strings from injecting extra HTTP headers.
// Called by HttpRequest() in http.cpp and unit-tested by rincast-streamer-tests.
inline bool HasHeaderInjection(const std::string& s) {
    for (char c : s) {
        if (c == '\r' || c == '\n' || c == '\0') return true;
    }
    return false;
}

// Returns true if a URL is non-empty and free of CR, LF, or NUL bytes.
// Prevents caller- or LAN-supplied URLs from injecting headers or truncating WinHttpCrackUrl input.
// Called by HttpRequest() in http.cpp and unit-tested by rincast-streamer-tests.
inline bool IsSafeHttpUrl(const std::string& url) {
    return !url.empty() && !HasHeaderInjection(url);
}

// Clamps a WinHTTP timeout in milliseconds into [100, 120000], defaulting non-positive values to 15000.
// Prevents 0 or negative timeouts from turning into infinite WinHTTP waits that stall shutdown.
// Called by HttpRequest() in http.cpp and unit-tested by rincast-streamer-tests.
inline int ClampHttpTimeoutMs(int timeoutMs) {
    if (timeoutMs <= 0) return 15000;
    return std::clamp(timeoutMs, 100, 120000);
}

// Bounds the next HTTP read chunk size so total buffered bytes never exceed maxBytes.
// Prevents a huge WinHttpQueryDataAvailable value from allocating unbounded memory before cap checks.
// Called by HttpRequest() in http.cpp and unit-tested by rincast-streamer-tests.
inline size_t ClampHttpReadSize(size_t currentBytes, size_t availBytes, size_t maxBytes = kMaxHttpBodyBytes) {
    if (currentBytes >= maxBytes || availBytes == 0) return 0;
    return std::min(availBytes, maxBytes - currentBytes);
}

struct HttpResponse {
    int status = 0;  // 0 = network error
    std::string body;
    json Json() const;
};

// extraHeaders replaces the default JSON headers (CRLF-terminated lines); such requests
// (router UPnP control) also bypass any system proxy.
HttpResponse HttpRequest(const std::string& method, const std::string& url, const std::string& body,
                         const std::string& bearer, int timeoutMs, const std::string& extraHeaders = {});

}  // namespace rcs
