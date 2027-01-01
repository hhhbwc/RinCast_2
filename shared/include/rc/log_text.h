// Headset log text helpers, shared by the headset pump (app.cpp) and the PC-side
// unit tests. Pure functions: no Android or filesystem dependencies.
#pragma once

#include <algorithm>
#include <cstddef>
#include <string>

namespace rc {

// Longest prefix of [buf, buf+n) that ends on a character boundary, so an 8 KB read
// never cuts a multibyte UTF-8 character in half. Mirrors HmdLogText's notion of a
// character start: a continuation byte where a lead is expected counts as one
// replaceable byte, an overlong or out-of-range lead as well.
inline size_t HmdLogBoundary(const char* buf, size_t n) {
    if (!buf || n == 0) return 0;
    size_t i = 0;
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(buf[i]);
        size_t seqLen = 1;
        if ((c & 0xE0) == 0xC0 && c >= 0xC2) seqLen = 2;
        else if ((c & 0xF0) == 0xE0) seqLen = 3;
        else if ((c & 0xF8) == 0xF0 && c <= 0xF4) seqLen = 4;
        if (seqLen == 1) {
            ++i;
            continue;
        }
        // Validate the same way HmdLogText does: a lead byte only starts a character if
        // its continuation bytes (and the overlong/surrogate range) are valid. An invalid
        // lead is one replaceable byte, so the boundary must not jump over it.
        const size_t avail = std::min(seqLen, n - i);
        bool validPrefix = true;
        for (size_t k = 1; k < avail; ++k) {
            const unsigned char ck = static_cast<unsigned char>(buf[i + k]);
            if ((ck & 0xC0) != 0x80) {
                validPrefix = false;
                break;
            }
            if (k == 1) {
                if (seqLen == 3 && ((c == 0xE0 && ck < 0xA0) || (c == 0xED && ck >= 0xA0))) {
                    validPrefix = false;
                    break;
                }
                if (seqLen == 4 && ((c == 0xF0 && ck < 0x90) || (c == 0xF4 && ck >= 0x90))) {
                    validPrefix = false;
                    break;
                }
            }
        }
        if (!validPrefix) {
            ++i;
            continue;
        }
        if (i + seqLen > n) break;  // complete character does not fit yet: stop before it
        i += seqLen;
    }
    return i;
}

// Keeps printable ASCII, \n/\r/\t, and valid UTF-8 multibyte sequences so Chinese
// names/paths survive while nlohmann::json::dump() is guaranteed never to throw.
inline std::string HmdLogText(const char* buf, size_t n) {
    std::string text;
    text.reserve(n);
    size_t i = 0;
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(buf[i]);
        if ((c >= 0x20 && c < 0x7f) || c == '\n' || c == '\r' || c == '\t') {
            text.push_back(char(c));
            ++i;
            continue;
        }
        size_t seqLen = 0;
        if ((c & 0xE0) == 0xC0 && c >= 0xC2) seqLen = 2;
        else if ((c & 0xF0) == 0xE0) seqLen = 3;
        else if ((c & 0xF8) == 0xF0 && c <= 0xF4) seqLen = 4;
        if (seqLen > 0 && i + seqLen <= n) {
            bool ok = true;
            for (size_t k = 1; k < seqLen; ++k) {
                if ((static_cast<unsigned char>(buf[i + k]) & 0xC0) != 0x80) {
                    ok = false;
                    break;
                }
            }
            if (ok && seqLen == 3) {
                const unsigned char c1 = static_cast<unsigned char>(buf[i + 1]);
                if ((c == 0xE0 && c1 < 0xA0) || (c == 0xED && c1 >= 0xA0)) ok = false;
            } else if (ok && seqLen == 4) {
                const unsigned char c1 = static_cast<unsigned char>(buf[i + 1]);
                if ((c == 0xF0 && c1 < 0x90) || (c == 0xF4 && c1 >= 0x90)) ok = false;
            }
            if (ok) {
                text.append(buf + i, seqLen);
                i += seqLen;
                continue;
            }
        }
        text.push_back('?');
        ++i;
    }
    return text;
}

// A log run id becomes part of a file name on the PC, so keep it to a safe alphabet.
// Returns false (and leaves `run` sanitized but unusable for naming) when the id must
// be rejected outright: empty or longer than 64 bytes.
inline bool SanitizeHmdLogRunId(std::string& run) {
    if (run.empty() || run.size() > 64) return false;
    for (char& c : run)
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '-' || c == '_'))
            c = '_';
    return true;
}

}  // namespace rc
