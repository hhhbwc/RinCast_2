// The input method of the window in front of the PC's keyboard: is it turning letters into
// another script right now? The headset's keyboard shows it and can switch it, because its
// key presses reach that window through the PC's input method like anyone else's typing.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace rcs::input {

enum class ImeMode : uint8_t { Unknown, Alphanumeric, Native };

struct ImeState {
    ImeMode mode = ImeMode::Unknown;
    std::string lang;  // "zh", "ja", "ko"; empty for a layout without an input method
    bool operator==(const ImeState&) const = default;
    const char* ModeName() const {
        switch (mode) {
            case ImeMode::Alphanumeric: return "alphanumeric";
            case ImeMode::Native: return "native";
            default: return "unknown";
        }
    }
};

// IME_CMODE_NATIVE, named here so the classification needs no <imm.h>.
inline constexpr int kImeNativeMode = 0x0001;

// The language of a keyboard layout, from the low word of its HKL. Only these three come with
// an input method on Windows; anything else types letters as pressed.
inline std::string ImeLangOf(uint32_t langId) {
    switch (langId & 0x3FF) {
        case 0x04: return "zh";
        case 0x11: return "ja";
        case 0x12: return "ko";
        default: return "";
    }
}

// What a layout and its input method's answer mean. `answered` is whether the input method
// answered IMC_GETCONVERSIONMODE at all (a window running as administrator does not answer
// a streamer that is not); `conversion` is its answer when it did.
inline ImeState ClassifyIme(uint32_t langId, bool answered, int conversion) {
    ImeState state;
    state.lang = ImeLangOf(langId);
    if (state.lang.empty()) {
        state.mode = ImeMode::Alphanumeric;
    } else {
        state.mode = !answered ? ImeMode::Unknown
                               : (conversion & kImeNativeMode) ? ImeMode::Native : ImeMode::Alphanumeric;
    }
    return state;
}

// The keys that switch the input method of a layout over: Chinese input methods all switch
// between their own script and letters on a tap of Shift, Korean on the Hangul key, and for
// anything else there is the shortcut to the next input method, the one Windows offers.
inline std::vector<uint16_t> ImeToggleKeys(uint32_t langId) {
    switch (langId & 0x3FF) {
        case 0x04: return {0x10 /* VK_SHIFT */};
        case 0x12: return {0x15 /* VK_HANGUL */};
        default: return {0x5B /* VK_LWIN */, 0x20 /* VK_SPACE */};
    }
}

// Those keys as a keyboard names them, for the log ("Shift", "Win+Space").
inline std::string ImeToggleLabel(uint32_t langId) {
    std::string out;
    for (uint16_t vk : ImeToggleKeys(langId)) {
        if (!out.empty()) out += '+';
        switch (vk) {
            case 0x10: out += "Shift"; break;
            case 0x15: out += "Hangul"; break;
            case 0x5B: out += "Win"; break;
            case 0x20: out += "Space"; break;
            default: out += "key"; break;
        }
    }
    return out;
}

// "zh native" for the log: the language and the mode ("alphanumeric" alone for a layout that has
// no input method).
inline std::string ImeLabel(const ImeState& state) {
    return state.lang.empty() ? std::string(state.ModeName()) : state.lang + " " + state.ModeName();
}

// How the last question to the window in front went, for the log.
struct ImeReading {
    uint32_t langId = 0;  // the low word of the window's keyboard layout, 0x0804 for Chinese (PRC)
    bool hasImeWindow = false;  // the window's input method gave a window to ask
    bool answered = false;
    int conversion = 0;  // the input method's answer, when it gave one
    uint32_t error = 0;  // the system's error code, when it did not
};

// ERROR_ACCESS_DENIED and ERROR_TIMEOUT by number, so this header needs no <windows.h>.
inline constexpr uint32_t kErrorAccessDenied = 5;
inline constexpr uint32_t kErrorTimeout = 1460;

// Why the window in front could not be read.
enum class ImeBlindness : uint8_t { None, NoInputMethod, HigherPrivilege, Busy, Silent };

inline ImeBlindness WhyImeUnknown(const ImeState& state, const ImeReading& reading) {
    if (state.mode != ImeMode::Unknown) return ImeBlindness::None;
    if (!reading.hasImeWindow) return ImeBlindness::NoInputMethod;
    if (reading.error == kErrorAccessDenied) return ImeBlindness::HigherPrivilege;
    if (reading.error == kErrorTimeout) return ImeBlindness::Busy;
    return ImeBlindness::Silent;
}

// The cause in a few words that finish "the window in front ...". Empty for none.
inline const char* Describe(ImeBlindness why) {
    switch (why) {
        case ImeBlindness::NoInputMethod: return "its input method gave no window to ask";
        case ImeBlindness::HigherPrivilege:
            return "it runs as administrator and does not answer a streamer that does not";
        case ImeBlindness::Busy: return "it is too busy to answer";
        case ImeBlindness::Silent: return "its input method did not answer";
        default: return "";
    }
}

// Asks the window in front. It never waits longer than a few milliseconds on a window that is
// busy, and a window that may not be asked reads as Unknown. How the question went is written
// to `reading` when given.
ImeState QueryForegroundIme(ImeReading* reading = nullptr);

// Switches the input method of the window in front over, with the keys a keyboard would use.
void ToggleForegroundIme();

// Asks four times a second on its own thread and reports each change. The question goes to
// another process, which must not be able to hold up a stream. A window that may not be asked
// is no news: the headset keeps showing the mode it last heard of, which is still the right
// one wherever one mode serves every window (Windows' usual setting).
class ImeWatcher {
   public:
    using Sink = std::function<void(const ImeState&)>;
    ~ImeWatcher() { Stop(); }
    // Reports the first reading at once, then every change. Starting again replaces the
    // watcher that was running.
    void Start(Sink sink, std::chrono::milliseconds period = std::chrono::milliseconds(250));
    // Returns once the thread is gone. Called from the watcher's own thread it can only latch the stop
    // flag (the loop ends within one 20 ms slice): joining oneself is a deadlock, and the handle left
    // behind is joined by the next Start from another thread or by ~ImeWatcher, so nothing is ever
    // destroyed joinable. The one limit of that contract: an owner destroyed without ever calling
    // Start or a foreign Stop again would leave that handle joinable here, which is std::terminate -
    // impossible through ClientSession, whose Close calls Stop() and whose sink captures the raw
    // session pointer, so the watcher thread never owns the last reference.
    void Stop();
    bool Running() const;

   private:
    void Run(Sink sink, std::chrono::milliseconds period);
    mutable std::mutex m_mutex;  // guards m_thread
    std::thread m_thread;
    std::atomic<bool> m_stop{false};
};

}  // namespace rcs::input
