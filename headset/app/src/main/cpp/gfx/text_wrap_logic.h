// Pure line-wrapping logic shared by the renderer and the headless tests.
#pragma once

#include <cmath>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace rv {

// Same decoding rules as NextCodepoint: advances at least one byte, returns U+FFFD on bad input.
inline uint32_t NextCodepointUtf8(const std::string& s, size_t& i) {
    if (i >= s.size()) return 0;
    const unsigned char c = static_cast<unsigned char>(s[i++]);
    if (c < 0x80) return c;
    if (c < 0xC2 || c > 0xF4) return 0xFFFDu;
    int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : 1;
    uint32_t cp = c & (0x3Fu >> extra);
    while (extra > 0) {
        if (i >= s.size()) return 0xFFFDu;
        const unsigned char cont = static_cast<unsigned char>(s[i]);
        if ((cont & 0xC0u) != 0x80u) return 0xFFFDu;
        i++;
        cp = (cp << 6) | (cont & 0x3Fu);
        extra--;
    }
    return cp;
}

// Chinese and Japanese have no spaces: any CJK character may end a line.
inline bool IsCjkCodepoint(uint32_t cp) {
    return (cp >= 0x2E80 && cp <= 0x9FFF) || (cp >= 0xF900 && cp <= 0xFAFF) || (cp >= 0xFF00 && cp <= 0xFFEF) ||
           (cp >= 0x20000 && cp <= 0x3FFFD);
}

// Breaks `text` into lines no wider than `maxWidth` (measured with `measure`).
// - CJK characters are single breakable units and never get a space inserted next to them;
//   a space in the source between two words is kept, and spaces are never invented.
// - Words wider than a line are split at code point boundaries.
// - When `maxHeight` and `lineHeight` are positive, only lines that fit are returned and the
//   last one is shortened with `ellipsize` to carry the remaining text's beginning.
template <typename MeasureFn, typename EllipsizeFn>
std::vector<std::string> WrapTextLines(const std::string& text, float maxWidth, float lineHeight, float maxHeight,
                                       MeasureFn&& measure, EllipsizeFn&& ellipsize) {
    std::vector<std::string> lines;
    if (text.empty()) return lines;
    const float width = maxWidth > 0.f ? maxWidth : 1e9f;
    const bool limitHeight = maxHeight > 0.f && lineHeight > 0.f;
    int maxLines = 0;
    if (limitHeight) {
        maxLines = static_cast<int>(std::floor((maxHeight + 0.5f) / lineHeight));
        if (maxLines < 1) maxLines = 1;
    }
    auto roomForNext = [&]() { return !limitHeight || static_cast<int>(lines.size()) + 1 < maxLines; };
    // Flattens the rest of the text into one line: whitespace runs and newlines become one space.
    auto flattenRest = [&](size_t from) {
        std::string out;
        bool pending = false;
        for (size_t k = from; k < text.size();) {
            const char ch = text[k];
            if (ch == ' ' || ch == '\n' || ch == '\t' || ch == '\r') {
                if (!out.empty()) pending = true;
                ++k;
                continue;
            }
            if (pending) {
                out.push_back(' ');
                pending = false;
            }
            const size_t s0 = k;
            NextCodepointUtf8(text, k);
            out.append(text, s0, k - s0);
        }
        return out;
    };
    auto finishWithEllipsis = [&](const std::string& prefix, size_t restFrom, bool addSpace) {
        const std::string rest = flattenRest(restFrom);
        std::string all = prefix;
        if (!rest.empty()) {
            if (addSpace && !all.empty()) all.push_back(' ');
            all += rest;
        }
        lines.push_back(ellipsize(all, width));
    };

    std::string cur;
    bool pendingSpace = false;
    size_t i = 0;
    while (i < text.size()) {
        if (text[i] == '\n') {
            const size_t after = i + 1;
            size_t probe = after;
            while (probe < text.size() && (text[probe] == ' ' || text[probe] == '\t' || text[probe] == '\r')) ++probe;
            if (probe < text.size() && !roomForNext()) {
                finishWithEllipsis(cur, after, true);
                return lines;
            }
            lines.push_back(std::move(cur));
            cur.clear();
            pendingSpace = false;
            i = after;
            continue;
        }
        if (text[i] == ' ' || text[i] == '\t' || text[i] == '\r') {
            if (!cur.empty()) pendingSpace = true;
            ++i;
            continue;
        }
        // One word: a single CJK character, or a run up to the next space, newline, or CJK character.
        const size_t wStart = i;
        size_t probe = i;
        const uint32_t cp = NextCodepointUtf8(text, probe);
        if (IsCjkCodepoint(cp)) {
            i = probe;
        } else {
            while (probe < text.size()) {
                if (text[probe] == ' ' || text[probe] == '\n' || text[probe] == '\t' || text[probe] == '\r') break;
                size_t p2 = probe;
                if (IsCjkCodepoint(NextCodepointUtf8(text, p2))) break;
                probe = p2;
            }
            i = probe;
        }
        const std::string word = text.substr(wStart, i - wStart);
        const bool sep = pendingSpace && !cur.empty();
        pendingSpace = false;
        const std::string candidate = cur.empty() ? word : (sep ? cur + " " + word : cur + word);
        if (measure(candidate) <= width) {
            cur = candidate;
            continue;
        }
        if (!cur.empty()) {
            if (measure(word) <= width) {
                if (!roomForNext()) {
                    finishWithEllipsis(cur, wStart, sep);
                    return lines;
                }
                lines.push_back(std::move(cur));
                cur.clear();
                cur = word;
                continue;
            }
            if (!roomForNext()) {
                finishWithEllipsis(cur, wStart, sep);
                return lines;
            }
            lines.push_back(std::move(cur));
            cur.clear();
        }
        // The word alone is wider than a line: split it at code point boundaries.
        size_t k = 0;
        while (k < word.size()) {
            size_t best = k;
            size_t p = k;
            while (p < word.size()) {
                size_t next = p;
                NextCodepointUtf8(word, next);
                const float w = measure(word.substr(k, next - k));
                if (w > width && best > k) break;
                best = next;
                p = next;
                if (w > width) break;  // a single glyph wider than the line still takes one slot
            }
            if (best <= k) best = word.size();  // defensive: always make progress
            if (best >= word.size()) {
                cur.assign(word, k, word.size() - k);
                break;
            }
            if (!roomForNext()) {
                const std::string rest = flattenRest(wStart + best);
                lines.push_back(ellipsize(word.substr(k, best - k) + rest, width));
                return lines;
            }
            lines.push_back(word.substr(k, best - k));
            k = best;
        }
    }
    if (!cur.empty()) lines.push_back(std::move(cur));
    return lines;
}

}  // namespace rv
