// Immediate-mode UI toolkit for VR panels.
#pragma once

#include <algorithm>
#include <functional>
#include <string>
#include <unordered_map>
#include <vector>

#include "../gfx/ui_renderer.h"

namespace rv {

namespace theme {
// Aero Paper light surfaces with one cobalt accent (matching PC Streamer).
// SetHighContrast(true) switches to the pure-black high-contrast dark palette.
inline Color kPanel = Color::Hex(0xF2F6FA);            // window canvas; scroll fades blend into it
inline Color kPanelTop = Color::Hex(0xF7FAFD);         // window canvas gradient top
inline Color kSidebar = Color::Hex(0xEBF1F8);          // navigation rail and status strips
inline Color kSurface = Color::Hex(0xFAFDFE);          // floating paper cards
inline Color kSurfaceElevated = Color::Hex(0xE8F0F8);  // wells, pills, inputs, slider tracks
inline Color kPanelBorder = Color::Hex(0xC5D3E3);
inline Color kBorderSubtle = Color::Hex(0xDCE5F0);
inline Color kText = Color::Hex(0x132030);
inline Color kMuted = Color::Hex(0x485B70);
inline Color kFaint = Color::Hex(0x64778B);            // AA on kSurface; softer than kMuted for disabled/placeholders
inline Color kEdge = Color::Hex(0x7388A0);             // outlines of controls
inline Color kAccent = Color::Hex(0x0C63D6);           // cobalt signal colour (5.45:1 on kSurface)
inline Color kAccentHover = Color::Hex(0x0952B5);
inline Color kOnAccent = Color::Hex(0xFAFDFE);
inline Color kOnDanger = Color::Hex(0xFAFDFE);
inline Color kGood = Color::Hex(0x137A4B);
inline Color kWarn = Color::Hex(0xA65208);
inline Color kDanger = Color::Hex(0xC42B35);
inline Color kDangerFill = Color::Hex(0xC42B35);
inline Color kDangerHover = Color::Hex(0xA62029);
inline Color kControl = Color::Hex(0xE6EEF7);
inline Color kControlHover = Color::Hex(0xD8E5F4);
inline Color kControlPress = Color::Hex(0xC8DAF0);
inline Color kSelected = Color::Hex(0xDFECFD);         // a chosen row, set apart from buttons
inline Color kQuiet = Color::Hex(0xEDF3FA);
inline Color kHover = Color::Hex(0xEBF2FA);            // under the pointer: rows, switches, icon buttons
inline Color kSelectedHover = Color::Hex(0xD1E3FB);    // a chosen row under the pointer
inline Color kSelectedPress = Color::Hex(0xC1D8F9);
inline Color kLine = Color::Hex(0xDCE5F0);
inline Color kAccentSubtle = Color::Hex(0xDFECFD);     // active chips, toggles, dock slots (opaque pastel)
inline Color kGoodBg = Color::Hex(0xE3F4EC);
inline Color kWarnBg = Color::Hex(0xFDF1E3);
inline Color kDangerBg = Color::Hex(0xFCEBEC);
inline Color kHoverOverlay = Color::Hex(0x0C63D6, 0.14f);  // hover wash over thumbnails
inline void SetHighContrast(bool on) {
    kPanel = Color::Hex(on ? 0x000000 : 0xF2F6FA);
    kPanelTop = Color::Hex(on ? 0x000000 : 0xF7FAFD);
    kSidebar = Color::Hex(on ? 0x000000 : 0xEBF1F8);
    kSurface = Color::Hex(on ? 0x0D0D0D : 0xFAFDFE);
    kSurfaceElevated = Color::Hex(on ? 0x1A1A1A : 0xE8F0F8);
    kPanelBorder = Color::Hex(on ? 0xFFFFFF : 0xC5D3E3);
    kBorderSubtle = Color::Hex(on ? 0xBDBDBD : 0xDCE5F0);
    kText = Color::Hex(on ? 0xFFFFFF : 0x132030);
    kMuted = Color::Hex(on ? 0xFFFFFF : 0x485B70);
    kFaint = Color::Hex(on ? 0xE6E6E6 : 0x64778B);
    kEdge = Color::Hex(on ? 0xFFFFFF : 0x7388A0);
    kAccent = Color::Hex(on ? 0x2EC4FF : 0x0C63D6);
    kAccentHover = Color::Hex(on ? 0x8ADFFF : 0x0952B5);
    kOnAccent = Color::Hex(on ? 0x000000 : 0xFAFDFE);
    kOnDanger = Color::Hex(on ? 0xFFFFFF : 0xFAFDFE);
    kGood = Color::Hex(on ? 0x4ADE80 : 0x137A4B);
    kWarn = Color::Hex(on ? 0xFFB84D : 0xA65208);
    kDanger = Color::Hex(on ? 0xFF6B63 : 0xC42B35);
    kDangerFill = Color::Hex(on ? 0xC62B24 : 0xC42B35);
    kDangerHover = Color::Hex(on ? 0xE03E36 : 0xA62029);
    kControl = Color::Hex(on ? 0x333333 : 0xE6EEF7);
    kControlHover = Color::Hex(on ? 0x525252 : 0xD8E5F4);
    kControlPress = Color::Hex(on ? 0x6B6B6B : 0xC8DAF0);
    kSelected = Color::Hex(on ? 0x284057 : 0xDFECFD);
    kQuiet = Color::Hex(on ? 0x1F1F1F : 0xEDF3FA);
    kHover = Color::Hex(on ? 0x404040 : 0xEBF2FA);
    kSelectedHover = Color::Hex(on ? 0x345270 : 0xD1E3FB);
    kSelectedPress = Color::Hex(on ? 0x406488 : 0xC1D8F9);
    kLine = Color::Hex(on ? 0xBDBDBD : 0xDCE5F0);
    kAccentSubtle = on ? Color::Hex(0x2EC4FF, 0.28f) : Color::Hex(0xDFECFD);
    kGoodBg = on ? Color::Hex(0x4ADE80, 0.24f) : Color::Hex(0xE3F4EC);
    kWarnBg = on ? Color::Hex(0xFFB84D, 0.24f) : Color::Hex(0xFDF1E3);
    kDangerBg = on ? Color::Hex(0xFF6B63, 0.28f) : Color::Hex(0xFCEBEC);
    kHoverOverlay = on ? Color::Hex(0xFFFFFF, 0.25f) : Color::Hex(0x0C63D6, 0.14f);
}
inline constexpr float kRadius = 10.f;      // buttons, rows, chips, inputs
inline constexpr float kCardRadius = 16.f;  // cards, callouts
inline constexpr float kPanelRadius = 16.f; // window and floating panel frames
}  // namespace theme

struct PointerState {
    bool hovering = false;   // ray is over this panel
    Vec2 pos;                // panel px
    bool down = false;       // trigger held
    bool pressed = false;    // went down this frame
    bool released = false;   // went up this frame
    float scroll = 0;        // thumbstick / wheel, px per frame
};

enum class ButtonStyle { Primary, Secondary, Quiet, Danger };

class Ui {
   public:
    explicit Ui(UiRenderer& r) : m_r(r) {}

    void Begin(const std::string& scope, const PointerState& p, float dt, float time);
    void End();
    // Drops hover, press, animation and scroll state kept for a window that was removed.
    void DropScope(const std::string& scope);
    UiRenderer& R() { return m_r; }
    float Time() const { return m_time; }
    float Dt() const { return m_dt; }
    bool WantsRedraw() const { return m_animating; }
    // Keeps the canvas redrawing every frame while it shows something that moves on its own.
    void RequestRedraw() { m_animating = true; }
    bool PointerCaptured() const { return m_active != 0; }
    // Fires once when a widget was clicked (for haptic feedback).
    bool ConsumeClick() {
        const bool c = m_clicked;
        m_clicked = false;
        return c;
    }
    // Text for the widget the pointer just moved to, for reading aloud.
    std::string ConsumeSpeech() {
        std::string s;
        s.swap(m_speech);
        return s;
    }
    // Says this next, e.g. a code or a state that changed by itself.
    void Announce(const std::string& text) { m_speech = text; }
    // Names the next widget, for widgets whose labels are drawn separately or are only an icon.
    void NextLabel(const std::string& label) { m_nextLabel = label; }
    bool ConsumeHoverChange() {
        const bool c = m_hoverChanged;
        m_hoverChanged = false;
        return c;
    }

    // Widgets
    bool Button(const char* id, const Rect& r, const std::string& label, const char* icon = nullptr,
                ButtonStyle style = ButtonStyle::Secondary, bool enabled = true, float textSize = 21.f);
    bool IconButton(const char* id, const Rect& r, const char* icon, bool active = false, const char* label = nullptr,
                    bool enabled = true, bool danger = false);
    // An on/off switch and its label on one line, 48 px high. r can be taller, to take in a hint below.
    bool Check(const char* id, const Rect& r, const std::string& label, bool& value, bool enabled = true);
    // One chip of an option group, with an optional note at the right. True when it was newly chosen.
    bool Radio(const char* id, const Rect& r, const std::string& label, bool selected, const std::string& note = {}, bool enabled = true);
    // A slider that's a bar with its value written in it.
    // mark: a value to show a tick at, such as a slider's normal setting.
    bool Bar(const char* id, const Rect& r, float& value, float min, float max, float step, const std::string& text, bool enabled = true, float mark = -1);
    // Clickable full-width row; draws hover background, returns clicked.
    bool Row(const char* id, const Rect& r, bool selected = false, bool enabled = true);
    // The same, for something that draws its own hover state.
    bool Hit(const char* id, const Rect& r, bool enabled = true);
    void Spinner(float cx, float cy, float radius, const Color& c);
    void Divider(float x, float y, float w);

    // Scroll region: content drawn between Begin/End is offset by the scroll amount.
    // With dragToScroll, pressing inside and moving turns into a scroll and cancels the
    // press — right for big row lists, wrong for dense forms where a trigger pull alone
    // moves the ray that far. Stick scrolling works either way.
    float BeginScroll(const char* id, const Rect& r, float contentHeight, bool dragToScroll = true);
    void EndScroll();

    // Damped animation value keyed by id.
    float Anim(const char* id, float target, float speed = 18.f);
    bool IsHot(const char* id) const;
    bool IsHeld(const char* id) const;

    // What's under the laser gets this outline, whatever it is.
    // Under the pointer: a lighter background, drawn before the content on top of it.
    void HoverFill(const Rect& r, float amount);
    // Over a picture, which has no background to change: it lightens.
    void HoverLighten(const Rect& r, float amount);

   private:
    uint64_t Id(const char* id) const;
    bool Interact(uint64_t id, const Rect& r, bool enabled, bool& hovered, bool& held);

    UiRenderer& m_r;
    std::string m_scope;
    uint64_t m_scopeHash = 0x44bd54d473cd3d44ULL;  // FNV-1a of the empty scope + '/'
    PointerState m_p;
    float m_dt = 0, m_time = 0;
    uint64_t m_hot = 0, m_lastHot = 0;
    uint64_t m_active = 0;
    struct WindowState {
        uint64_t active = 0;  // widget holding the press
        uint64_t hot = 0;     // widget hovered last frame
    };
    std::unordered_map<std::string, WindowState> m_windowState;
    std::unordered_map<std::string, std::unordered_map<uint64_t, float>> m_anim;
    std::unordered_map<std::string, std::unordered_map<uint64_t, float>> m_scroll;
    std::unordered_map<uint64_t, float>& AnimMap() { return m_anim[m_scope]; }
    std::unordered_map<uint64_t, float>& ScrollMap() { return m_scroll[m_scope]; }
    std::vector<Rect> m_clipStack;
    std::vector<float> m_scrollOffset;
    struct ScrollBar {
        bool visible = false;
        bool hovered = false;
        bool dragging = false;
        bool hasMoreAbove = false;
        bool hasMoreBelow = false;
        Rect viewport;
        Rect track;
        Rect thumb;
    };
    std::vector<ScrollBar> m_scrollBars;
    uint64_t m_scrollBarDrag = 0;
    float m_scrollBarGrabOffset = 0.f;
    bool m_animating = false;
    bool m_clicked = false;
    bool m_hoverChanged = false;
    // Dragging a scroll region (works with pinches as well as triggers).
    std::string m_speech, m_nextLabel, m_hotLabel;
    uint64_t m_scrollDrag = 0;
    float m_scrollDragY = 0, m_scrollDragDistance = 0;
    bool m_scrolling = false;
    // Pulling the trigger moves the ray: a bar stays put until it's clearly being dragged.
    float m_barPressX = 0;
    bool m_barMoving = false;
};

}  // namespace rv
