#pragma once

#include <cstddef>
#include <cstdint>
#include <set>
#include <string>
#include <string_view>

namespace rv::kb {

inline bool ShouldAutoReleaseMissingReleaseEvent(bool down, bool pressed, bool released, bool slotActive) {
    return slotActive && !down && !pressed && !released;
}

template <typename SlotT, typename IsShiftFn>
inline bool IsShiftSlotHeld(const SlotT* slots, int count, IsShiftFn&& isShiftItem) {
    if (!slots) return false;
    for (int i = 0; i < count; ++i) {
        const int held = slots[i].held;
        if (held >= 0 && isShiftItem(held)) return true;
    }
    return false;
}

inline void ResetTransientMods(bool caps, const std::set<std::string>& locks,
                               bool& shift, bool& ctrl, bool& altm, bool& meta, bool& fn,
                               bool& shiftTyped) {
    shiftTyped = false;
    if (!caps) shift = false;
    if (!locks.count("ctrl")) ctrl = false;
    if (!locks.count("alt-mod")) altm = false;
    if (!locks.count("super")) meta = false;
    if (!locks.count("fn")) fn = false;
}

template <typename CharsFn, typename UpperFn>
inline bool UppercaseFirstCharSafe(std::string& word, CharsFn&& splitChars, UpperFn&& upperChar) {
    auto cs = splitChars(word);
    if (cs.empty()) return false;
    cs[0] = upperChar(cs[0]);
    word.clear();
    for (const auto& c : cs) word += c;
    return true;
}

inline constexpr uint16_t kVkCtrl = 0x11;
inline constexpr uint16_t kVkAlt = 0x12;
inline constexpr uint16_t kVkDel = 0x2E;
inline constexpr uint16_t kVkLWin = 0x5B;
inline constexpr uint16_t kVkF1 = 0x70;

inline int ResolveShortcutCombo(std::string_view act, uint16_t out[3]) {
    if (!out) return 0;
    if (act == "win-v") {
        out[0] = kVkLWin;
        out[1] = static_cast<uint16_t>('V');
        return 2;
    }
    if (act == "ctrl-alt-del") {
        out[0] = kVkCtrl;
        out[1] = kVkAlt;
        out[2] = kVkDel;
        return 3;
    }
    return 0;
}

inline uint16_t ResolveMinimalFnKey(char ch) {
    if (ch >= '1' && ch <= '9') return static_cast<uint16_t>(kVkF1 + (ch - '1'));
    if (ch == '0') return static_cast<uint16_t>(kVkF1 + 9);
    if (ch == '-') return static_cast<uint16_t>(kVkF1 + 10);
    if (ch == '=') return static_cast<uint16_t>(kVkF1 + 11);
    return 0;
}

// A swipe: at least two keys crossed, and a path long enough not to be a tap that wobbled.
inline bool IsSwipeTrajectory(size_t keyCount, float length, float keyWidth) {
    return keyCount >= 2 && length >= keyWidth * 1.3f;
}

// How long a held key waits before repeating again: keys repeat at a steady 0.05 s; the
// keys that move the cursor or erase speed up after 0.8 s of holding.
inline float RepeatInterval(float heldFor, bool accelerates) {
    if (!accelerates) return 0.05f;
    return heldFor < 0.8f ? 0.07f : 0.03f;
}

// Left edge of a pop-up label centered on `center`, kept inside [margin, panelWidth - w - margin].
inline float ClampTooltipLeft(float center, float w, float panelWidth, float margin) {
    const float want = center - w / 2;
    const float maxLeft = panelWidth - w - margin;
    if (maxLeft <= margin) return margin;
    if (want < margin) return margin;
    if (want > maxLeft) return maxLeft;
    return want;
}

// The input method of the PC's window in front, as the PC reports it (rc::msg::kImeState):
// whether it is turning the letters this keyboard sends into another script.
enum class ImeMode : uint8_t { Unknown, Alphanumeric, Native };

struct ImeState {
    ImeMode mode = ImeMode::Unknown;
    std::string lang;  // zh, ja, ko; empty for a layout without an input method
    bool operator==(const ImeState&) const = default;
};

// The "mode" of that message. Anything but the two names it knows leaves nothing known.
inline ImeMode ParseImeMode(std::string_view mode) {
    if (mode == "native") return ImeMode::Native;
    if (mode == "alphanumeric") return ImeMode::Alphanumeric;
    return ImeMode::Unknown;
}

// What the keyboard's top bar shows for it: empty while there is nothing to show. Only glyphs
// the font has - Chinese and Japanese for their own script, letters for every layout's
// letter mode, Korean by its name.
inline std::string ImeBadge(const ImeState& ime) {
    switch (ime.mode) {
        case ImeMode::Unknown: return "";
        case ImeMode::Native:
            if (ime.lang == "zh") return "中";
            if (ime.lang == "ja") return "あ";
            if (ime.lang == "ko") return "KO";
            return "";  // native, but a language the bar has no badge for: say nothing
        case ImeMode::Alphanumeric: return "EN";
    }
    return "";
}

}  // namespace rv::kb
