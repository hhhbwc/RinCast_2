#include "ime_state.h"

#include "input_injector.h"
#include "rc/platform.h"
#include "util.h"

#include <windows.h>
#include <imm.h>

#include <algorithm>

#pragma comment(lib, "imm32.lib")

namespace rcs::input {

namespace {

// Asking a window of another process: give up quickly on one that is busy, and at once on one
// that is hung.
constexpr UINT kAskFlags = SMTO_ABORTIFHUNG | SMTO_ERRORONEXIT;
constexpr UINT kAskTimeoutMs = 40;
// IMC_GETCONVERSIONMODE. The SDK's imm.h leaves the first few of these unnamed (its list
// starts at 0x0007), and every input method knows this one by its number.
constexpr WPARAM kImcGetConversionMode = 0x0001;

// The keyboard layout a window's thread types with, by language id (the low word of its HKL).
uint32_t KeyboardLangIdOf(HWND window) {
    if (!window) return 0;
    const DWORD thread = GetWindowThreadProcessId(window, nullptr);
    if (!thread) return 0;
    return uint32_t(reinterpret_cast<UINT_PTR>(GetKeyboardLayout(thread)) & 0xFFFFu);
}

}  // namespace

ImeState QueryForegroundIme(ImeReading* reading) {
    // How the question went goes out with the answer, when the caller keeps the log.
    ImeReading detail;
    const auto finish = [&](ImeState state) {
        if (reading) *reading = detail;
        return state;
    };
    const HWND front = GetForegroundWindow();
    const uint32_t langId = KeyboardLangIdOf(front);
    detail.langId = langId;
    // A layout without an input method needs no question: its letters go out as pressed.
    if (ImeLangOf(langId).empty()) return finish(ClassifyIme(langId, false, 0));
    const HWND imeWnd = ImmGetDefaultIMEWnd(front);
    detail.hasImeWindow = imeWnd != nullptr;
    if (!imeWnd) return finish(ClassifyIme(langId, false, 0));
    DWORD_PTR answer = 0;
    SetLastError(ERROR_SUCCESS);
    const LRESULT asked = SendMessageTimeout(imeWnd, WM_IME_CONTROL, kImcGetConversionMode, 0, kAskFlags,
                                             kAskTimeoutMs, &answer);
    detail.answered = asked != 0;
    detail.conversion = int(answer);
    detail.error = asked ? 0 : uint32_t(GetLastError());
    return finish(ClassifyIme(langId, asked != 0, int(answer)));
}

void ToggleForegroundIme() {
    const HWND front = GetForegroundWindow();
    if (!front) {
        RC_LOGW("Input method: the headset asked to switch, but no window is in front");
        return;
    }
    const uint32_t langId = KeyboardLangIdOf(front);
    // Use the layout read once: a foreground layout switch between two queries would otherwise
    // make the logged layout disagree with the keys actually sent.
    const std::vector<uint16_t> keys = ImeToggleKeys(langId);
    RC_LOGI("Input method: the headset asked to switch the window in front over (layout %04X, keys %s)", langId,
            ImeToggleLabel(langId).c_str());
    for (uint16_t vk : keys) Key(vk, true);
    for (auto it = keys.rbegin(); it != keys.rend(); ++it) Key(*it, false);
}

bool ImeWatcher::Running() const {
    std::lock_guard lock(m_mutex);
    return m_thread.joinable() && !m_stop.load(std::memory_order_relaxed);
}

void ImeWatcher::Start(Sink sink, std::chrono::milliseconds period) {
    std::lock_guard lock(m_mutex);
    if (m_thread.joinable()) {
        if (m_thread.get_id() == std::this_thread::get_id()) {
            // R32 P1-5: restarting from inside the sink used to assign over a joinable thread,
            // which is std::terminate. The watcher cannot replace itself; the owner restarts it.
            RC_LOGW("Input method: the watcher asked to restart itself; ignored");
            return;
        }
        m_stop.store(true, std::memory_order_relaxed);
        // A watcher stopped from one of its own callbacks has already latched m_stop and exits
        // within one slice, so this join is short (bounded by one query plus a 20 ms slice).
        m_thread.join();
    }
    if (!sink) {
        m_stop.store(true, std::memory_order_relaxed);
        return;
    }
    period = std::max(period, std::chrono::milliseconds(20));
    m_stop.store(false, std::memory_order_relaxed);
    try {
        m_thread = std::thread([this, sink = std::move(sink), period] { Run(sink, period); });
        RC_LOGI("Input method: watching the window in front, every %d ms", int(period.count()));
    } catch (const std::exception& e) {
        RC_LOGW("Failed to start the input method watcher: %s", e.what());
    }
}

void ImeWatcher::Stop() {
    // The join stays under m_mutex, as it always was: the loop and its sink never take this mutex, so
    // it cannot wait on a lock a thread it is waiting for needs. It must not be the watcher's own
    // thread, which is the case the guard below skips: the latch above ends that loop within one
    // 20 ms slice, and the handle it leaves behind is joined by the next Start from the owner's thread
    // (or by ~ImeWatcher), so no handle is ever destroyed joinable (R32 P1-5).
    std::lock_guard lock(m_mutex);
    const bool wasRunning = m_thread.joinable() && !m_stop.load(std::memory_order_relaxed);
    m_stop.store(true, std::memory_order_relaxed);
    if (m_thread.joinable() && m_thread.get_id() != std::this_thread::get_id()) m_thread.join();
    if (wasRunning) RC_LOGI("Input method: no longer watching the window in front");
}

void ImeWatcher::Run(Sink sink, std::chrono::milliseconds period) {
    constexpr auto kSlice = std::chrono::milliseconds(20);
    // A window that cannot be read is said once per cause, and said again after this long, so a
    // log that covers an hour still shows it near whatever went wrong in that hour.
    constexpr ULONGLONG kBlindReminderMs = 300000;
    // Require consecutive Unknown polls before logging blindness so brief 40 ms UI stalls on
    // a busy foreground window do not flap "cannot read" / "reading again" every second.
    constexpr int kBlindLogStreak = 3;
    ImeState last;
    bool heard = false;
    ImeReading reading;
    ImeBlindness loggedBlindness = ImeBlindness::None;
    ULONGLONG loggedBlindnessMs = 0;
    bool wasBlind = false;
    int blindStreak = 0;
    while (!m_stop.load(std::memory_order_relaxed)) {
        const ImeState before = last;
        const bool first = !heard;
        const ImeState state = QueryForegroundIme(&reading);
        // Only a state the PC could actually read is news, and only when it is new.
        const bool news = state.mode != ImeMode::Unknown && (!heard || !(state == last));
        if (news) {
            heard = true;
            last = state;
            if (sink) sink(state);
        }
        if (state.mode == ImeMode::Unknown) {
            if (blindStreak < kBlindLogStreak) ++blindStreak;
            if (blindStreak >= kBlindLogStreak) {
                wasBlind = true;
                const ImeBlindness why = WhyImeUnknown(state, reading);
                const ULONGLONG now = GetTickCount64();
                if (why != loggedBlindness || now - loggedBlindnessMs >= kBlindReminderMs) {
                    loggedBlindness = why;
                    loggedBlindnessMs = now;
                    RC_LOGI("Input method: cannot read the window in front (layout %04X, %s); the headset keeps showing "
                            "%s",
                            reading.langId, Describe(why), ImeLabel(last).c_str());
                }
            }
        } else {
            blindStreak = 0;
            const bool cameBack = wasBlind;
            wasBlind = false;
            loggedBlindness = ImeBlindness::None;
            if (news) {
                // What the window in front is now, and what it was (nothing yet, on the first reading).
                RC_LOGI("Input method: window in front now %s%s (layout %04X, conversion=0x%04X)",
                        ImeLabel(state).c_str(),
                        first ? ", first reading" : rc::StrFormat(", was %s", ImeLabel(before).c_str()).c_str(),
                        reading.langId, unsigned(reading.conversion));
            } else if (cameBack) {
                RC_LOGI("Input method: reading the window in front again: %s (layout %04X, conversion=0x%04X)",
                        ImeLabel(state).c_str(), reading.langId, unsigned(reading.conversion));
            }
        }
        // Slept in short slices, so Stop() is answered at once.
        for (auto left = period;
             left > std::chrono::milliseconds::zero() && !m_stop.load(std::memory_order_relaxed);
             left -= kSlice) {
            std::this_thread::sleep_for(std::min(left, kSlice));
        }
    }
}

}  // namespace rcs::input
