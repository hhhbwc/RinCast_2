#pragma once

#include <set>
#include <string>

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

}  // namespace rv::kb
