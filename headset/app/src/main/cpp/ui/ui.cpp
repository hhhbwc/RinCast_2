#include "ui.h"

#include <cmath>
#include <algorithm>
#include <cstdio>

#include "app/strings.h"

namespace rv {

namespace {

constexpr uint64_t kSaltHover = 0x9E3779B97F4A7C15ULL;
constexpr uint64_t kSaltPress = 0xBF58476D1CE4E5B9ULL;
constexpr uint64_t kSaltCheck = 0x94D049BB133111EBULL;
constexpr uint64_t kSaltToggle = 0x517CC1B727220A95ULL;
constexpr uint64_t kSaltRadio = 0xD6E8FEB86659FD93ULL;
constexpr uint64_t kSaltRow = 0xA0761D6478BD642FULL;
constexpr uint64_t kSaltBarSmooth = 0xC6BC279692B5C323ULL;
constexpr uint64_t kSaltBarGlow = 0xDB4F0B9175AE2165ULL;

bool IsLightTheme() { return theme::kPanel.r > 0.5f; }

constexpr uint64_t MixKey(uint64_t id, uint64_t salt) {
    return (id ^ salt) * 1099511628211ULL;
}

template <typename AnimMap>
float AnimHashed(AnimMap& anim, float dt, bool& animating, uint64_t key, float target, float speed) {
    auto it = anim.find(key);
    if (it == anim.end()) it = anim.emplace(key, target).first;
    it->second = Damp(it->second, target, speed, dt);
    if (std::fabs(it->second - target) > 0.002f) animating = true;
    else it->second = target;
    return it->second;
}

}  // namespace

uint64_t Ui::Id(const char* id) const {
    // FNV-1a over scope + id.
    uint64_t h = m_scopeHash;
    for (const char* p = id; *p; p++) h = (h ^ uint8_t(*p)) * 1099511628211ULL;
    return h;
}

void Ui::Begin(const std::string& scope, const PointerState& p, float dt, float time) {
    // One Ui serves every window in turn, so the pressed and hovered widgets are
    // kept per window; otherwise drawing one window would cancel a press in another.
    m_scope = scope;
    uint64_t sh = 1469598103934665603ULL;
    for (char c : m_scope) sh = (sh ^ uint8_t(c)) * 1099511628211ULL;
    m_scopeHash = (sh ^ '/') * 1099511628211ULL;
    m_p = p;
    m_dt = dt;
    m_time = time;
    m_animating = false;
    WindowState& s = m_windowState[scope];
    m_active = s.active;
    m_lastHot = s.hot;
    m_hot = 0;
    if (!p.down && !p.released) m_active = 0;
    m_clipStack.clear();
    m_scrollOffset.clear();
    m_scrollBars.clear();
    m_nextLabel.clear();
}

void Ui::DropScope(const std::string& scope) {
    m_windowState.erase(scope);
    m_anim.erase(scope);
    m_scroll.erase(scope);
}

void Ui::End() {
    if (m_hot != m_lastHot && m_hot != 0) {
        m_hoverChanged = true;
        m_speech = m_hotLabel;
    }
    if (m_p.released) m_active = 0;
    WindowState& s = m_windowState[m_scope];
    s.active = m_active;
    s.hot = m_hot;
}

bool Ui::IsHot(const char* id) const { return m_hot == Id(id); }
bool Ui::IsHeld(const char* id) const { return m_active == Id(id) && m_p.down; }

float Ui::Anim(const char* id, float target, float speed) {
    return AnimHashed(AnimMap(), m_dt, m_animating, Id(id), target, speed);
}

bool Ui::Interact(uint64_t id, const Rect& r, bool enabled, bool& hovered, bool& held) {
    Rect hit = r;
    const bool inClip = m_clipStack.empty() || m_clipStack.back().Contains(m_p.pos);
    hovered = enabled && inClip && m_p.hovering && hit.Contains(m_p.pos) && (m_active == 0 || m_active == id);
    if (hovered) m_hot = id;
    if (hovered && m_p.pressed) m_active = id;
    // Keep active drags (e.g. sliders) alive even when the ray exits the scroll clip rect.
    held = enabled && m_active == id && m_p.down;
    // Pulling the trigger or pinching moves the ray a little: the press stays on the
    // widget it started on, with some tolerance when it lets go.
    const bool inClipRelease = m_clipStack.empty() || m_clipStack.back().Inset(-30.f).Contains(m_p.pos);
    const bool clicked = enabled && m_active == id && m_p.released && inClipRelease && hit.Inset(-30.f).Contains(m_p.pos);
    if (clicked) m_clicked = true;
    return clicked;
}

bool Ui::Button(const char* id, const Rect& r, const std::string& label, const char* icon, ButtonStyle style,
                bool enabled, float textSize) {
    bool hovered, held;
    const uint64_t wid = Id(id);
    const bool clicked = Interact(wid, r, enabled, hovered, held);
    if (hovered) m_hotLabel = !m_nextLabel.empty() ? m_nextLabel : label;
    m_nextLabel.clear();
    const float h = AnimHashed(AnimMap(), m_dt, m_animating, MixKey(wid, kSaltHover), hovered ? 1.f : 0.f, 30.f);
    const float p = AnimHashed(AnimMap(), m_dt, m_animating, MixKey(wid, kSaltPress), held ? 1.f : 0.f, 40.f);
    const bool light = IsLightTheme();
    Color bg, fg = theme::kText;
    switch (style) {
        case ButtonStyle::Primary:
            bg = Mix(theme::kAccent, theme::kAccentHover, h);
            fg = theme::kOnAccent;
            break;
        case ButtonStyle::Secondary:
            bg = light ? Mix(theme::kSurface, theme::kHover, h) : Mix(theme::kControl, theme::kControlHover, h);
            break;
        case ButtonStyle::Quiet: bg = Mix(theme::kQuiet, theme::kControlHover, h); break;
        case ButtonStyle::Danger:
            bg = Mix(theme::kDangerFill, theme::kDangerHover, h);
            fg = theme::kOnDanger;
            break;
    }
    if (held) bg = style == ButtonStyle::Primary ? theme::kAccent : style == ButtonStyle::Danger ? theme::kDangerFill : theme::kControlPress;
    if (!enabled) {
        bg = theme::kControl.WithAlpha(0.55f);
        fg = theme::kFaint;
    }
    const Rect br = r.Inset(p * 1.5f);
    // Subtle elevation shadows on light Aero Paper surfaces; omitted in high-contrast dark mode.
    if (enabled && light && !held) {
        if (style == ButtonStyle::Primary) {
            m_r.Shadow({br.x, br.y + 2.f, br.w, br.h}, theme::kRadius, 8.f + 5.f * h, theme::kAccent.WithAlpha(0.18f + 0.10f * h));
        } else if (style == ButtonStyle::Secondary) {
            m_r.Shadow({br.x, br.y + 1.5f, br.w, br.h}, theme::kRadius, 6.f + 4.f * h, Color::Hex(0x132030, 0.05f + 0.04f * h));
        } else if (style == ButtonStyle::Danger) {
            m_r.Shadow({br.x, br.y + 2.f, br.w, br.h}, theme::kRadius, 8.f + 4.f * h, theme::kDanger.WithAlpha(0.18f + 0.08f * h));
        }
    }
    // Floating paper outline lifts secondary and danger buttons off the surface.
    if (enabled && style == ButtonStyle::Secondary) {
        const Color edge = held ? theme::kAccent
                                : light ? Mix(theme::kPanelBorder, theme::kAccent, h * 0.85f)
                                        : Mix(theme::kBorderSubtle, theme::kEdge, h);
        m_r.RectBorder(br, bg, theme::kRadius, edge, 1.5f);
    } else if (enabled && style == ButtonStyle::Danger) {
        m_r.RectBorder(br, bg, theme::kRadius, theme::kDanger.WithAlpha(0.85f), 1.5f);
    } else if (enabled && style == ButtonStyle::Quiet && h > 0.01f) {
        m_r.RectBorder(br, bg, theme::kRadius, theme::kBorderSubtle.WithAlpha(0.85f * h), 1.5f);
    } else {
        m_r.RectFill(br, bg, theme::kRadius);
    }
    const float size = textSize;
    const float iconSize = 26.f;
    const float textW = label.empty() ? 0 : m_r.Measure(label, size, Face::SemiBold);
    const float gap = icon && !label.empty() ? 10.f : 0.f;
    const float maxTextW = std::max(0.f, br.w - 16.f - (icon ? iconSize + gap : 0.f));
    const float drawTextW = std::min(textW, maxTextW);
    const float total = (icon ? iconSize : 0) + gap + drawTextW;
    float x = br.x + std::max(8.f, (br.w - total) / 2);
    if (icon) {
        m_r.Icon(icon, x + iconSize / 2, br.y + br.h / 2, iconSize, fg);
        x += iconSize + gap;
    }
    if (!label.empty() && drawTextW > 0.f) m_r.TextIn(label, {x, br.y, drawTextW + 2, br.h}, size, fg, Face::SemiBold);
    return clicked;
}

bool Ui::IconButton(const char* id, const Rect& r, const char* icon, bool active, const char* label, bool enabled, bool danger) {
    bool hovered, held;
    const uint64_t wid = Id(id);
    const bool clicked = Interact(wid, r, enabled, hovered, held);
    if (hovered) m_hotLabel = label ? label : !m_nextLabel.empty() ? m_nextLabel : icon;
    m_nextLabel.clear();
    const float h = AnimHashed(AnimMap(), m_dt, m_animating, MixKey(wid, kSaltHover), hovered ? 1.f : 0.f, 30.f);
    const float p = AnimHashed(AnimMap(), m_dt, m_animating, MixKey(wid, kSaltPress), held ? 1.f : 0.f, 40.f);
    const Rect br = r.Inset(p * 1.2f);
    if (danger && enabled) {
        if (IsLightTheme() && !held)
            m_r.Shadow({br.x, br.y + 1.5f, br.w, br.h}, theme::kRadius, 7.f + 3.f * h, theme::kDanger.WithAlpha(0.18f + 0.08f * h));
        m_r.RectBorder(br, held ? theme::kDangerFill : Mix(theme::kDangerFill, theme::kDangerHover, h), theme::kRadius, theme::kDanger.WithAlpha(0.85f), 1.5f);
    } else if (held && enabled) {
        m_r.RectFill(br, theme::kControlPress, theme::kRadius);
    } else if (active && enabled) {
        m_r.RectBorder(br, Mix(theme::kAccentSubtle, theme::kSelectedHover, h), theme::kRadius, theme::kAccent.WithAlpha(0.45f + 0.35f * h), 1.5f);
    } else {
        HoverFill(br, h);
        if (enabled && h > 0.01f) m_r.RectBorder(br, Color(0, 0, 0, 0), theme::kRadius, theme::kBorderSubtle.WithAlpha(h), 1.f);
    }
    Color fg = !enabled ? theme::kFaint : danger ? theme::kOnDanger : active ? Mix(theme::kAccent, theme::kAccentHover, h) : theme::kText;
    if (label) {
        // Icon and label stay together, centered, whatever the button's height.
        const float iconH = 36, textH = 26, top = br.y + (br.h - iconH - textH - 2) / 2;
        m_r.Icon(icon, br.x + br.w / 2, top + iconH / 2, iconH, fg);
        const Face face = active ? Face::SemiBold : Face::Medium;
        const float maxTextW = std::max(1.f, br.w - 4.f);
        float fontSize = 18.f;
        const float measured = m_r.GetFont().Measure(label, fontSize, face);
        if (measured > maxTextW && measured > 0.f) {
            fontSize = std::max(13.f, fontSize * (maxTextW / measured));
        }
        m_r.TextIn(label, {br.x + 2, top + iconH + 2, maxTextW, textH}, fontSize, fg, face, Align::Center);
    } else {
        m_r.Icon(icon, br.x + br.w / 2, br.y + br.h / 2, br.h * 0.56f, fg);
    }
    if (active && !danger) {
        const float barW = std::max(22.f, std::min(40.f, br.w - 22.f));
        m_r.RectFill({br.x + (br.w - barW) * 0.5f, br.Bottom() - 6.f, barW, 3.5f}, theme::kAccent, 1.75f);
    }
    return clicked;
}

bool Ui::Check(const char* id, const Rect& r, const std::string& label, bool& value, bool enabled) {
    bool hovered, held;
    const uint64_t wid = Id(id);
    const bool clicked = Interact(wid, r, enabled, hovered, held);
    if (clicked) value = !value;
    if (hovered)
        m_hotLabel = (m_nextLabel.empty() ? label : m_nextLabel) +
                     (value ? std::string(", ") + Tr("speech.on") : std::string(", ") + Tr("speech.off"));
    if (clicked) m_speech = value ? Tr("speech.on") : Tr("speech.off");
    m_nextLabel.clear();
    const float h = AnimHashed(AnimMap(), m_dt, m_animating, MixKey(wid, kSaltCheck), hovered ? 1.f : 0.f, 30.f);
    const float t = AnimHashed(AnimMap(), m_dt, m_animating, MixKey(wid, kSaltToggle), value ? 1.f : 0.f, 28.f);
    if (held) m_r.RectFill(r, theme::kControlPress, theme::kRadius);
    else HoverFill(r, h);
    // A pill switch at the right end of the row: floating white knob with cobalt halo on hover/on.
    const bool light = IsLightTheme();
    const Rect track{r.Right() - 64, r.y + 10, 52, 28};
    if (enabled && (h > 0.01f || held)) {
        const float halo = held ? 0.24f : (0.14f + 0.06f * t) * h;
        m_r.RectFill(track.Inset(-3.f), theme::kAccent.WithAlpha(halo), 17.f);
    }
    const Color offFill = enabled ? (light ? theme::kControl : theme::kSurfaceElevated) : theme::kControl;
    const Color offEdge = enabled ? Mix(theme::kEdge, theme::kAccent, h * 0.55f) : theme::kControlHover;
    const Color onFill = enabled ? Mix(theme::kAccent, theme::kAccentHover, h * 0.5f) : theme::kControlHover;
    m_r.RectBorder(track, Mix(offFill, onFill, t), 14.f, Mix(offEdge, onFill, t), 2.f);
    const float kx = track.x + 14.f + 24.f * t, ky = track.y + 14.f;
    if (light && enabled) m_r.Shadow({kx - 10.f, ky - 9.f, 20.f, 20.f}, 10.f, 4.f, Color::Hex(0x132030, 0.18f));
    const Color knobFill = !enabled ? theme::kFaint
                                    : light ? theme::kSurface : Mix(theme::kEdge, theme::kOnAccent, t);
    const Color knobRing = !enabled ? theme::kControlHover
                                    : light ? Mix(theme::kEdge.WithAlpha(0.55f), theme::kAccent.WithAlpha(0.30f), t)
                                            : Mix(theme::kEdge, theme::kOnAccent, t);
    m_r.RectBorder({kx - 10.5f, ky - 10.5f, 21.f, 21.f}, knobFill, 10.5f, knobRing, 1.5f);
    m_r.TextIn(label, {r.x + 12, r.y, std::max(1.f, r.w - 88.f), 48}, 21, enabled ? theme::kText : theme::kFaint);
    return clicked;
}

bool Ui::Radio(const char* id, const Rect& r, const std::string& label, bool selected, const std::string& note, bool enabled) {
    bool hovered, held;
    const uint64_t wid = Id(id);
    const bool clicked = Interact(wid, r, enabled, hovered, held);
    if (hovered)
        m_hotLabel = (m_nextLabel.empty() ? "" : m_nextLabel + ": ") + label + (note.empty() ? "" : ", " + note) +
                     (selected ? std::string(", ") + Tr("speech.selected") : std::string());
    if (clicked && !selected) m_speech = label + std::string(", ") + Tr("speech.selected");
    m_nextLabel.clear();
    const float h = AnimHashed(AnimMap(), m_dt, m_animating, MixKey(wid, kSaltRadio), hovered ? 1.f : 0.f, 30.f);
    const float p = AnimHashed(AnimMap(), m_dt, m_animating, MixKey(wid, kSaltPress), held ? 1.f : 0.f, 40.f);
    const bool light = IsLightTheme();
    // Each option is a chip: picked chips get a crisp cobalt outline and lift, unselected sit on floating paper.
    const Rect box = r.Inset(2.f + p * 1.f, 3.f + p * 1.f);
    if (selected) {
        if (light && enabled && !held)
            m_r.Shadow({box.x, box.y + 1.5f, box.w, box.h}, theme::kRadius, 6.f + 3.f * h, theme::kAccent.WithAlpha(0.14f + 0.06f * h));
        if (held && enabled) m_r.RectBorder(box, theme::kSelectedPress, theme::kRadius, theme::kAccent, 2.f);
        else m_r.RectBorder(box, Mix(theme::kAccentSubtle, theme::kSelectedHover, h), theme::kRadius,
                            enabled ? theme::kAccent : theme::kControlHover, 2.f);
    } else {
        if (held) m_r.RectFill(box, theme::kControlPress, theme::kRadius);
        else if (light) m_r.RectBorder(box, Mix(theme::kSurface, theme::kHover, h), theme::kRadius,
                                       Mix(theme::kPanelBorder, theme::kAccent, h * 0.75f), 1.5f);
        else m_r.RectBorder(box, Mix(theme::kControl, theme::kControlHover, h), theme::kRadius,
                            Mix(theme::kBorderSubtle, theme::kEdge, h), 1.5f);
    }
    const Face face = selected ? Face::SemiBold : Face::Medium;
    const Color fg = !enabled ? theme::kFaint : selected ? theme::kText : theme::kMuted;
    const bool dot = selected && enabled && box.w >= 120.f;
    if (dot) {
        m_r.Circle(box.x + 18.f, box.y + box.h * 0.5f, 7.f, theme::kAccent.WithAlpha(0.20f));
        m_r.Circle(box.x + 18.f, box.y + box.h * 0.5f, 4.2f, theme::kAccent);
    }
    if (!note.empty()) {
        const float noteW = m_r.Measure(note, 20, Face::Medium) + 20.f;
        const float labelLeft = dot ? 26.f : 12.f;
        const float labelMaxW = std::max(1.f, box.w - labelLeft - noteW);
        const float tw = std::min(m_r.Measure(label, 21, face), labelMaxW);
        const float tx = box.x + labelLeft + std::max(0.f, (labelMaxW - tw) * 0.5f);
        m_r.TextIn(label, {tx, box.y, labelMaxW, box.h}, 21, fg, face);
        m_r.TextIn(note, {box.x, box.y, box.w - 12, box.h}, 20, theme::kMuted, Face::Medium, Align::Right);
    } else {
        // The label stays centred in the chip but keeps clear of the dot when it has to shrink.
        const float left = dot ? 26.f : 0.f, right = dot ? 10.f : 0.f;
        m_r.TextIn(label, {box.x + left, box.y, std::max(1.f, box.w - left - right), box.h}, 21, fg, face, Align::Center);
    }
    return clicked && !selected;
}

bool Ui::Bar(const char* id, const Rect& r, float& value, float min, float max, float step, const std::string& text, bool enabled, float mark) {
    bool hovered, held;
    const uint64_t wid = Id(id);
    Interact(wid, r, enabled, hovered, held);
    if (hovered) m_hotLabel = (m_nextLabel.empty() ? "" : m_nextLabel + ", ") + text;
    m_nextLabel.clear();
    bool changed = false;
    const uint64_t smoothKey = MixKey(wid, kSaltBarSmooth);
    auto& anim = AnimMap();
    auto smoothIt = anim.find(smoothKey);
    if (held && m_p.pressed) {
        m_barPressX = m_p.pos.x;
        if (smoothIt == anim.end()) smoothIt = anim.emplace(smoothKey, m_p.pos.x).first;
        else smoothIt->second = m_p.pos.x;
        m_barMoving = false;
    }
    if (held && !m_p.pressed && !m_barMoving && std::fabs(m_p.pos.x - m_barPressX) > 12.f) {
        m_barMoving = true;
        // Start smooth tracking from the press point so crossing the 12 px deadzone does not snap abruptly.
        if (smoothIt == anim.end()) smoothIt = anim.emplace(smoothKey, m_barPressX).first;
        else smoothIt->second = m_barPressX;
    }
    if (held && m_barMoving) {
        if (smoothIt == anim.end()) smoothIt = anim.emplace(smoothKey, m_p.pos.x).first;
        smoothIt->second = Damp(smoothIt->second, m_p.pos.x, 35.f, m_dt);
        if (std::fabs(smoothIt->second - m_p.pos.x) > 0.5f) m_animating = true;
    }
    const float span = max - min;
    const float trackW = r.w - 16.f;
    if (held && (m_p.pressed || m_barMoving) && span > 0.f && trackW > 0.f) {
        const float sampleX = (m_p.pressed || smoothIt == anim.end()) ? m_p.pos.x : smoothIt->second;
        float v = min + Clamp01((sampleX - r.x - 8.f) / trackW) * span;
        if (step > 0) v = std::round(v / step) * step;
        v = std::clamp(v, min, max);
        if (v != value) {
            value = v;
            changed = true;
        }
    }
    const float t = (span > 0.f && std::isfinite(value)) ? Clamp01((value - min) / span) : 0.f;
    // A line and a solid handle, in a taller area that's easy to hit. The value is written by whoever labels it.
    // The line runs the full width, lining up with the label above; the handle stays on it.
    const float cy = r.y + r.h / 2, x0 = r.x, x1 = r.Right();
    const float hx = x0 + 8 + (x1 - x0 - 16) * t;
    const float hAnim = AnimHashed(AnimMap(), m_dt, m_animating, MixKey(wid, kSaltHover), hovered ? 1.f : 0.f, 30.f);
    const float heldAnim = AnimHashed(AnimMap(), m_dt, m_animating, MixKey(wid, kSaltBarGlow), held ? 1.f : 0.f, 40.f);
    // The hover plate stays below the label/value pill drawn above the bar rect, and clears the
    // tray/row bottom: the old -6 inset painted over the label text whenever the slider was hovered.
    HoverFill({x0 - 6.f, r.y + 6.f, r.w + 12.f, r.h - 12.f}, std::max(hAnim, heldAnim));
    // A 10 px rounded track with a filled cobalt run and a white-core, cobalt-ring floating thumb.
    const float th = 10.f;
    m_r.RectBorder({x0, cy - th * 0.5f, x1 - x0, th}, !enabled ? theme::kControl : theme::kSurfaceElevated, th * 0.5f,
                   theme::kBorderSubtle, 1.f);
    if (enabled) {
        const float fw = hx - x0;
        if (fw > 1.f) m_r.RectFill({x0, cy - th * 0.5f, std::max(fw, th), th}, theme::kAccent, th * 0.5f);
    }
    // The usual value, unless the handle is on it anyway.
    if (span > 0.f && mark >= min && mark <= max && std::fabs(value - mark) > span * 0.01f) {
        const float mx = x0 + 8 + (x1 - x0 - 16) * (mark - min) / span;
        m_r.RectFill({mx - 1.f, cy - th * 0.5f - 4.f, 2.f, th + 8.f}, theme::kMuted.WithAlpha(0.75f), 1.f);
    }
    if (enabled) {
        const float glow = std::max(hAnim * 0.65f, heldAnim);
        const float thumbR = 11.f + 1.f * heldAnim;
        if (glow > 0.01f) m_r.Circle(hx, cy, thumbR + 7.f, theme::kAccent.WithAlpha(0.24f * glow));
        if (IsLightTheme())
            m_r.Shadow({hx - thumbR, cy - thumbR + 1.5f, thumbR * 2.f, thumbR * 2.f}, thumbR, 5.f, Color::Hex(0x132030, 0.16f));
        const Color coreFill = IsLightTheme() ? theme::kSurface : theme::kOnAccent;
        const Color ringColor = Mix(theme::kAccent, theme::kAccentHover, std::max(hAnim, heldAnim));
        m_r.RectBorder({hx - thumbR, cy - thumbR, thumbR * 2.f, thumbR * 2.f}, coreFill, thumbR, ringColor, 3.f);
    }
    return changed;
}

bool Ui::Row(const char* id, const Rect& r, bool selected, bool enabled) {
    bool hovered, held;
    const uint64_t wid = Id(id);
    const bool clicked = Interact(wid, r, enabled, hovered, held);
    if (hovered) m_hotLabel = m_nextLabel + (selected ? std::string(", ") + Tr("speech.selected") : std::string());
    m_nextLabel.clear();
    const float h = AnimHashed(AnimMap(), m_dt, m_animating, MixKey(wid, kSaltRow), hovered ? 1.f : 0.f, 30.f);
    if (selected) m_r.RectFill(r, held ? theme::kSelectedPress : Mix(theme::kSelected, theme::kSelectedHover, h), theme::kRadius);
    else if (held) m_r.RectFill(r, theme::kControlPress, theme::kRadius);
    else HoverFill(r, h);
    return clicked;
}

void Ui::HoverFill(const Rect& r, float amount) {
    if (amount > 0.01f) m_r.RectFill(r, theme::kHover.WithAlpha(amount), theme::kRadius);
}

void Ui::HoverLighten(const Rect& r, float amount) {
    if (amount > 0.01f) m_r.RectFill(r, theme::kHoverOverlay.WithAlpha(amount), theme::kRadius);
}

bool Ui::Hit(const char* id, const Rect& r, bool enabled) {
    bool hovered, held;
    const bool clicked = Interact(Id(id), r, enabled, hovered, held);
    if (hovered) m_hotLabel = m_nextLabel;
    m_nextLabel.clear();
    return clicked;
}

void Ui::Spinner(float cx, float cy, float radius, const Color& c) {
    m_r.Arc(cx, cy, radius, radius * 0.22f, std::fmod(m_time * 5.5f, 6.2831853f), 4.4f, c);
    m_animating = true;
}

void Ui::Divider(float x, float y, float w) { m_r.RectFill({x, y, w, 2.f}, theme::kLine); }

float Ui::BeginScroll(const char* id, const Rect& r, float contentHeight, bool dragToScroll) {
    const uint64_t key = Id(id);
    float& offset = ScrollMap()[key];
    if (m_p.hovering && r.Contains(m_p.pos)) offset += m_p.scroll;
    // Drag to scroll. A press that turns into a drag no longer clicks what it started on.
    if (dragToScroll && m_active == 0 && m_p.pressed && m_p.hovering && r.Contains(m_p.pos)) {
        m_scrollDrag = key;
        m_scrollDragY = m_p.pos.y;
        m_scrollDragDistance = 0;
        m_scrolling = false;
    }
    if (m_scrollDrag == key) {
        if (!dragToScroll || (m_scrolling && m_active != 1) || (!m_scrolling && m_active != 0 && m_active != 1)) {
            m_scrollDrag = 0;
            m_scrolling = false;
        } else if (m_p.down && std::isfinite(m_p.pos.y)) {
            const float delta = m_scrollDragY - m_p.pos.y;
            m_scrollDragY = m_p.pos.y;
            // How far the ray got from the press, not the path it shook along.
            m_scrollDragDistance += delta;
            if (contentHeight > r.h && (m_scrolling || std::fabs(m_scrollDragDistance) > 40.f)) {
                m_scrolling = true;
                offset += delta;
                m_active = 1;  // no widget has this id
            }
        } else {
            m_scrollDrag = 0;
            m_scrolling = false;
        }
    }
    const float maxOffset = std::max(0.f, contentHeight - r.h);
    offset = std::clamp(offset, 0.f, maxOffset);
    // Defer vertical scrollbar drawing to EndScroll() outside the content rect's right edge
    // so right-aligned buttons/sliders never paint over or collide with the scrollbar.
    // Also support direct laser grabbing/dragging on the scrollbar track and thumb.
    ScrollBar sb;
    if (r.h > 0.f && maxOffset > 0.f) {
        sb.visible = true;
        const float barX = r.Right() + 12.f;
        const float barH = std::min(r.h, std::max(40.f, r.h * r.h / contentHeight));
        const float travel = std::max(1.f, r.h - barH);
        const float curBarY = r.y + travel * (offset / maxOffset);
        const Rect hitTrack{barX - 10.f, r.y, 26.f, r.h};
        const bool overBar = m_p.hovering && hitTrack.Contains(m_p.pos);
        if (overBar && m_p.pressed && m_active == 0) {
            m_scrollBarDrag = key;
            m_active = key ^ 0x534252ULL;
            if (m_p.pos.y >= curBarY && m_p.pos.y <= curBarY + barH) {
                m_scrollBarGrabOffset = m_p.pos.y - curBarY;
            } else {
                m_scrollBarGrabOffset = barH * 0.5f;
                const float t = Clamp01((m_p.pos.y - r.y - m_scrollBarGrabOffset) / travel);
                offset = t * maxOffset;
            }
        }
        if (m_scrollBarDrag == key) {
            if (m_p.down && m_active == (key ^ 0x534252ULL)) {
                if (std::isfinite(m_p.pos.y)) {
                    const float t = Clamp01((m_p.pos.y - r.y - m_scrollBarGrabOffset) / travel);
                    offset = t * maxOffset;
                }
            } else {
                m_scrollBarDrag = 0;
            }
        }
        offset = std::clamp(offset, 0.f, maxOffset);
        sb.viewport = r;
        sb.hasMoreAbove = offset > 1.f;
        sb.hasMoreBelow = offset < maxOffset - 1.f;
        const float barY = r.y + travel * (offset / maxOffset);
        sb.hovered = overBar;
        sb.dragging = (m_scrollBarDrag == key);
        const float w = (sb.hovered || sb.dragging) ? 10.f : 8.f;
        const float x = barX - (w - 6.f) * 0.5f;
        sb.track = {x, r.y, w, r.h};
        sb.thumb = {x, barY, w, barH};
    } else if (m_scrollBarDrag == key) {
        m_scrollBarDrag = 0;
    }
    m_r.PushClip(r);
    Rect clip{r.x, r.y, std::max(0.f, r.w), std::max(0.f, r.h)};
    if (!m_clipStack.empty()) {
        const Rect& p = m_clipStack.back();
        const float x0 = std::max(clip.x, p.x), y0 = std::max(clip.y, p.y);
        const float x1 = std::min(clip.Right(), p.Right()), y1 = std::min(clip.Bottom(), p.Bottom());
        clip = {x0, y0, std::max(0.f, x1 - x0), std::max(0.f, y1 - y0)};
    }
    m_clipStack.push_back(clip);
    m_scrollOffset.push_back(offset);
    m_scrollBars.push_back(sb);
    return offset;
}

void Ui::EndScroll() {
    m_r.PopClip();
    if (!m_clipStack.empty()) m_clipStack.pop_back();
    if (!m_scrollOffset.empty()) m_scrollOffset.pop_back();
    if (!m_scrollBars.empty()) {
        const ScrollBar sb = m_scrollBars.back();
        m_scrollBars.pop_back();
        if (sb.visible) {
            // Fading the clipped content into the canvas at either edge shows there is more to scroll to.
            const float fadeH = 26.f;
            if (sb.viewport.h > fadeH * 2.f) {
                if (sb.hasMoreAbove)
                    m_r.Gradient({sb.viewport.x, sb.viewport.y, sb.viewport.w, fadeH}, theme::kPanelTop, theme::kPanelTop.WithAlpha(0.f));
                if (sb.hasMoreBelow)
                    m_r.Gradient({sb.viewport.x, sb.viewport.Bottom() - fadeH, sb.viewport.w, fadeH}, theme::kPanel.WithAlpha(0.f), theme::kPanel);
            }
            m_r.RectFill(sb.track, theme::kLine.WithAlpha(sb.hovered || sb.dragging ? 0.65f : 0.35f), sb.track.w * 0.5f);
            const Color thumbColor = sb.dragging ? theme::kAccent : sb.hovered ? theme::kAccentHover : theme::kEdge.WithAlpha(0.85f);
            if (sb.hovered || sb.dragging)
                m_r.RectFill(sb.thumb.Inset(-1.5f), theme::kAccent.WithAlpha(sb.dragging ? 0.22f : 0.14f), sb.thumb.w * 0.5f + 1.5f);
            m_r.RectFill(sb.thumb, thumbColor, 3.f);
        }
    }
}

}  // namespace rv
