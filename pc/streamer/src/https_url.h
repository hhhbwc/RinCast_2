// Shared https URL validation for the streamer's webview boundary.
//
// The webview only navigates internal https://app.rincast/ pages; every other link
// that leaves the webview (openUrl UI message, NewWindowRequested) must be a plain
// https URL. The call sites used to hand-roll prefix checks with mixed case
// handling and no host validation, so they share these helpers instead.
#pragma once

#include <cwchar>
#include <string>

namespace rcs {

namespace https_url_detail {

constexpr size_t kHttpsSchemeLen = 8;  // "https://"
constexpr size_t kInternalPrefixLen = 20;  // "https://app.rincast/"

constexpr wchar_t AsciiLower(wchar_t c) {
    return (c >= L'A' && c <= L'Z') ? static_cast<wchar_t>(c + 32) : c;
}

constexpr char AsciiLower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c + 32) : c;
}

inline bool SchemeIsHttps(const wchar_t* url) {
    for (size_t i = 0; i < kHttpsSchemeLen; ++i) {
        if (AsciiLower(url[i]) != AsciiLower(L"https://"[i])) return false;
    }
    return true;
}

inline bool SchemeIsHttps(const std::string& url) {
    for (size_t i = 0; i < kHttpsSchemeLen; ++i) {
        if (AsciiLower(url[i]) != AsciiLower("https://"[i])) return false;
    }
    return true;
}

// First character after the scheme: a non-empty host must not start with a path
// separator, fragment/query marker, or a stray colon.
inline bool HostStartsValidly(wchar_t c) {
    return c != L'\0' && c != L'/' && c != L'\\' && c != L'?' && c != L'#' && c != L':' && c != L'@';
}

inline bool HostStartsValidly(char c) {
    return c != '\0' && c != '/' && c != '\\' && c != '?' && c != '#' && c != ':' && c != '@';
}

}  // namespace https_url_detail

// True if `url` is a non-empty https URL with a non-empty host:
// scheme is https:// (case-insensitive), the host starts with a legal character,
// and the whole string carries no ASCII control chars, DEL, double quotes, or bare
// spaces (spaces must be percent-encoded).
inline bool RcIsHttpsUrlWithHost(const wchar_t* url) {
    if (!url || *url == L'\0') return false;
    size_t len = 0;
    for (const wchar_t* p = url; *p != L'\0'; ++p) {
        const wchar_t c = *p;
        if (c < 0x20 || c == 0x7F || c == L'"' || c == L' ') return false;
        ++len;
    }
    if (len <= https_url_detail::kHttpsSchemeLen) return false;
    if (!https_url_detail::SchemeIsHttps(url)) return false;
    return https_url_detail::HostStartsValidly(url[https_url_detail::kHttpsSchemeLen]);
}

inline bool RcIsHttpsUrlWithHost(const std::string& url) {
    if (url.empty()) return false;
    for (unsigned char c : url) {
        if (c < 0x20 || c == 0x7F || c == '"' || c == ' ') return false;
    }
    if (url.size() <= https_url_detail::kHttpsSchemeLen) return false;
    if (!https_url_detail::SchemeIsHttps(url)) return false;
    return https_url_detail::HostStartsValidly(url[https_url_detail::kHttpsSchemeLen]);
}

// True only for internal app pages: an https URL under https://app.rincast/
// (case-insensitive). The bare host "https://app.rincast" without a trailing slash
// is rejected, matching the pre-existing navigation boundary.
inline bool RcIsInternalAppUrl(const wchar_t* url) {
    if (!RcIsHttpsUrlWithHost(url)) return false;
    size_t len = 0;
    for (const wchar_t* p = url; *p != L'\0'; ++p) ++len;
    if (len < https_url_detail::kInternalPrefixLen) return false;
    return _wcsnicmp(url, L"https://app.rincast/", https_url_detail::kInternalPrefixLen) == 0;
}

}  // namespace rcs
