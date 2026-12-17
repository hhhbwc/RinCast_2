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
constexpr uint64_t kSaltRadio = 0xD6E8FEB86659FD93ULL;
constexpr uint64_t kSaltRow = 0xA0761D6478BD642FULL;
constexpr uint64_t kSaltBarSmooth = 0xC6BC279692B5C323ULL;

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
    uint64_t h = 1469598103934665603ULL;
    for (char c : m_scope) h = (h ^ uint8_t(c)) * 1099511628211ULL;
    h = (h ^ '/') * 1099511628211ULL;
    for (const char* p = id; *p; p++) h = (h ^ uint8_t(*p)) * 1099511628211ULL;
    return h;
}

void Ui::Begin(const std::string& scope, const PointerState& p, float dt, float time) {
    // One Ui serves every window in turn, so the pressed and hovered widgets are
    // kept per window; otherwise drawing one window would cancel a press in another.
    m_scope = scope;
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
    return AnimHashed(m_anim, m_dt, m_animating, Id(id), target, speed);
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
    if (hovered) m_hotLabel = label.empty() ? m_nextLabel : label;
    m_nextLabel.clear();
    const float h = AnimHashed(m_anim, m_dt, m_animating, MixKey(wid, kSaltHover), hovered ? 1.f : 0.f, 30.f);
    const float p = AnimHashed(m_anim, m_dt, m_animating, MixKey(wid, kSaltPress), held ? 1.f : 0.f, 40.f);
    Color bg, fg = theme::kText;
    switch (style) {
        case ButtonStyle::Primary:
            bg = Mix(theme::kAccent, theme::kAccentHover, h);
            fg = theme::kOnAccent;
            break;
        case ButtonStyle::Secondary: bg = Mix(theme::kControl, theme::kControlHover, h); break;
        case ButtonStyle::Quiet: bg = Mix(theme::kQuiet, theme::kHover, h); break;
        case ButtonStyle::Danger: bg = Mix(theme::kDangerFill, theme::kDangerHover, h); break;
    }
    if (held) bg = style == ButtonStyle::Primary ? theme::kAccent : style == ButtonStyle::Danger ? theme::kDangerFill : theme::kControlPress;
    if (!enabled) {
        bg = theme::kControl.WithAlpha(0.55f);
        fg = theme::kFaint;
    }
    const Rect br = r.Inset(p * 1.5f);
    m_r.RectFill(br, bg, theme::kRadius);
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
    const bool clicked = Interact(Id(id), r, enabled, hovered, held);
    if (hovered) m_hotLabel = label ? label : !m_nextLabel.empty() ? m_nextLabel : icon;
    m_nextLabel.clear();
    const float h = AnimHashed(m_anim, m_dt, m_animating, MixKey(Id(id), kSaltHover), hovered ? 1.f : 0.f, 30.f);
    if (danger && enabled) m_r.RectFill(r, held ? theme::kDangerFill : Mix(theme::kDangerFill, theme::kDangerHover, h), theme::kRadius);
    else if (held) m_r.RectFill(r, theme::kControlPress, theme::kRadius);
    else HoverFill(r, h);
    Color fg = !enabled ? theme::kFaint : theme::kText;
    if (label) {
        // Icon and label stay together, centered, whatever the button's height.
        const float iconH = 36, textH = 26, top = r.y + (r.h - iconH - textH - 2) / 2;
        m_r.Icon(icon, r.x + r.w / 2, top + iconH / 2, iconH, fg);
        const Face face = active ? Face::SemiBold : Face::Medium;
        const float maxTextW = std::max(1.f, r.w - 4.f);
        float fontSize = 18.f;
        const float measured = m_r.GetFont().Measure(label, fontSize, face);
        if (measured > maxTextW && measured > 0.f) {
            fontSize = std::max(13.f, fontSize * (maxTextW / measured));
        }
        m_r.TextIn(label, {r.x + 2, top + iconH + 2, maxTextW, textH}, fontSize, fg, face, Align::Center);
    } else {
        m_r.Icon(icon, r.x + r.w / 2, r.y + r.h / 2, r.h * 0.56f, fg);
    }
    if (active) m_r.RectFill({r.x + 16, r.Bottom() - 5, r.w - 32, 5}, theme::kAccent);
    return clicked;
}

bool Ui::Check(const char* id, const Rect& r, const std::string& label, bool& value, bool enabled) {
    bool hovered, held;
    const bool clicked = Interact(Id(id), r, enabled, hovered, held);
    if (clicked) value = !value;
    if (hovered) m_hotLabel = (m_nextLabel.empty() ? label : m_nextLabel) + (value ? ", on" : ", off");
    if (clicked) m_speech = value ? Tr("speech.on") : Tr("speech.off");
    m_nextLabel.clear();
    const float h = AnimHashed(m_anim, m_dt, m_animating, MixKey(Id(id), kSaltCheck), hovered ? 1.f : 0.f, 30.f);
    if (held) m_r.RectFill(r, theme::kControlPress, theme::kRadius);
    else HoverFill(r, h);
    const Rect box{r.x + 8, r.y + 9, 30, 30};
    if (value) {
        m_r.RectFill(box, enabled ? theme::kAccent : theme::kControlHover, 3);
        m_r.Icon("check", box.x + 15, box.y + 15, 28, enabled ? theme::kOnAccent : theme::kText);
    } else {
        m_r.RectBorder(box, Color(0, 0, 0, 1), 3, enabled ? theme::kEdge : theme::kControlHover, 2.f);
    }
    m_r.TextIn(label, {box.Right() + 14, r.y, std::max(1.f, r.w - 60.f), 48}, 21, enabled ? theme::kText : theme::kFaint);
    return clicked;
}

bool Ui::Radio(const char* id, const Rect& r, const std::string& label, bool selected, const std::string& note, bool enabled) {
    bool hovered, held;
    const bool clicked = Interact(Id(id), r, enabled, hovered, held);
    if (hovered) m_hotLabel = (m_nextLabel.empty() ? "" : m_nextLabel + ": ") + label + (note.empty() ? "" : ", " + note) + (selected ? ", selected" : "");
    if (clicked && !selected) m_speech = label + ", selected";
    m_nextLabel.clear();
    const float h = AnimHashed(m_anim, m_dt, m_animating, MixKey(Id(id), kSaltRadio), hovered ? 1.f : 0.f, 30.f);
    if (held) m_r.RectFill(r, theme::kControlPress, theme::kRadius);
    else HoverFill(r, h);
    const float cx = r.x + 23, cy = r.y + r.h / 2;
    if (!selected) m_r.RectBorder({cx - 15, cy - 15, 30, 30}, Color(0, 0, 0, 1), 15, enabled ? theme::kEdge : theme::kControlHover, 2.f);
    if (selected) {
        m_r.Circle(cx, cy, 15, enabled ? theme::kAccent : theme::kControlHover);
        m_r.Circle(cx, cy, 6, enabled ? theme::kOnAccent : theme::kText);
    }
    const float textX = r.x + 52;
    m_r.TextIn(label, {textX, r.y, std::max(1.f, r.w - (textX - r.x) - 4.f), r.h}, 21, enabled ? theme::kText : theme::kFaint);
    if (!note.empty()) m_r.TextIn(note, {r.x, r.y, r.w - 2, r.h}, 20, theme::kMuted, Face::Medium, Align::Right);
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
    auto smoothIt = m_anim.find(smoothKey);
    if (held && m_p.pressed) {
        m_barPressX = m_p.pos.x;
        if (smoothIt == m_anim.end()) smoothIt = m_anim.emplace(smoothKey, m_p.pos.x).first;
        else smoothIt->second = m_p.pos.x;
        m_barMoving = false;
    }
    if (held && !m_p.pressed && !m_barMoving && std::fabs(m_p.pos.x - m_barPressX) > 12.f) {
        m_barMoving = true;
        // Start smooth tracking from the press point so crossing the 12 px deadzone does not snap abruptly.
        if (smoothIt == m_anim.end()) smoothIt = m_anim.emplace(smoothKey, m_barPressX).first;
        else smoothIt->second = m_barPressX;
    }
    if (held && m_barMoving) {
        if (smoothIt == m_anim.end()) smoothIt = m_anim.emplace(smoothKey, m_p.pos.x).first;
        smoothIt->second = Damp(smoothIt->second, m_p.pos.x, 35.f, m_dt);
        if (std::fabs(smoothIt->second - m_p.pos.x) > 0.5f) m_animating = true;
    }
    const float span = max - min;
    const float trackW = r.w - 16.f;
    if (held && (m_p.pressed || m_barMoving) && span > 0.f && trackW > 0.f) {
        const float sampleX = (m_p.pressed || smoothIt == m_anim.end()) ? m_p.pos.x : smoothIt->second;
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
    HoverFill(r.Inset(-6), hovered || held ? 1.f : 0.f);
    m_r.RectFill({x0, cy - 3, x1 - x0, 6}, !enabled ? theme::kControl : theme::kEdge, 3);
    if (enabled) m_r.RectFill({x0, cy - 3, hx - x0, 6}, theme::kAccent, 3);
    // The usual value, unless the handle is on it anyway.
    if (span > 0.f && mark >= min && mark <= max && std::fabs(value - mark) > span * 0.01f) {
        const float mx = x0 + 8 + (x1 - x0 - 16) * (mark - min) / span;
        m_r.RectFill({mx - 1, cy + 8, 2, 10}, theme::kMuted);
    }
    if (enabled) m_r.RectFill({hx - 8, cy - 18, 16, 36}, theme::kText, 3);
    return changed;
}

bool Ui::Row(const char* id, const Rect& r, bool selected, bool enabled) {
    bool hovered, held;
    const bool clicked = Interact(Id(id), r, enabled, hovered, held);
    if (hovered) m_hotLabel = m_nextLabel + (selected ? ", selected" : "");
    m_nextLabel.clear();
    const float h = AnimHashed(m_anim, m_dt, m_animating, MixKey(Id(id), kSaltRow), hovered ? 1.f : 0.f, 30.f);
    if (selected) m_r.RectFill(r, held ? theme::kSelectedPress : Mix(theme::kSelected, theme::kSelectedHover, h), theme::kRadius);
    else if (held) m_r.RectFill(r, theme::kControlPress, theme::kRadius);
    else HoverFill(r, h);
    return clicked;
}

void Ui::HoverFill(const Rect& r, float amount) {
    if (amount > 0.01f) m_r.RectFill(r, theme::kHover.WithAlpha(amount), theme::kRadius);
}

void Ui::HoverLighten(const Rect& r, float amount) {
    if (amount > 0.01f) m_r.RectFill(r, Color(1, 1, 1, 0.25f * amount), theme::kRadius);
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
    float& offset = m_scroll[key];
    if (m_p.hovering && r.Contains(m_p.pos)) offset += m_p.scroll;
    // Drag to scroll. A press that turns into a drag no longer clicks what it started on.
    if (dragToScroll && m_p.pressed && m_p.hovering && r.Contains(m_p.pos)) {
        m_scrollDrag = key;
        m_scrollDragY = m_p.pos.y;
        m_scrollDragDistance = 0;
        m_scrolling = false;
    }
    if (m_scrollDrag == key) {
        if (!dragToScroll) {
            m_scrollDrag = 0;
        } else if (m_p.down && m_p.hovering) {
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
        }
    }
    const float maxOffset = std::max(0.f, contentHeight - r.h);
    offset = std::clamp(offset, 0.f, maxOffset);
    // Defer vertical scrollbar drawing to EndScroll() outside the content rect's right edge
    // so right-aligned buttons/sliders never paint over or collide with the scrollbar.
    // Also support direct laser grabbing/dragging on the scrollbar track and thumb.
    ScrollBar sb;
    if (maxOffset > 0) {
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
            if (m_p.down) {
                const float t = Clamp01((m_p.pos.y - r.y - m_scrollBarGrabOffset) / travel);
                offset = t * maxOffset;
            } else {
                m_scrollBarDrag = 0;
            }
        }
        offset = std::clamp(offset, 0.f, maxOffset);
        const float barY = r.y + travel * (offset / maxOffset);
        sb.hovered = overBar;
        sb.dragging = (m_scrollBarDrag == key);
        const float w = (sb.hovered || sb.dragging) ? 8.f : 6.f;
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
            m_r.RectFill(sb.track, theme::kLine.WithAlpha(sb.hovered || sb.dragging ? 0.55f : 0.35f), 3.f);
            const Color thumbColor = sb.dragging ? theme::kAccent : sb.hovered ? theme::kText : theme::kEdge;
            m_r.RectFill(sb.thumb, thumbColor, 3.f);
        }
    }
}

}  // namespace rv
