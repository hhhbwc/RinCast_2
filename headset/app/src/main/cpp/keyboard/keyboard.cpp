#include "keyboard.h"

#include <algorithm>
#include <cmath>

#include "app/strings.h"
#include "nlohmann/json.hpp"
#include "platform/assets.h"
#include "rc/platform.h"
#include "ui/window.h"

namespace rv::kb {

namespace {

// Windows virtual-key codes for BetterFrame's key names
enum : uint16_t {
    VK_BACK = 0x08, VK_TAB = 0x09, VK_ENTER = 0x0D, VK_SHIFT = 0x10, VK_CTRL = 0x11, VK_ALT = 0x12, VK_PAUSE = 0x13,
    VK_ESC = 0x1B, VK_SPACE = 0x20, VK_PGUP = 0x21, VK_PGDN = 0x22, VK_END = 0x23, VK_HOME = 0x24, VK_LEFT = 0x25,
    VK_UP = 0x26, VK_RIGHT = 0x27, VK_DOWN = 0x28, VK_PRTSC = 0x2C, VK_INS = 0x2D, VK_DEL = 0x2E, VK_WIN = 0x5B,
    VK_F1 = 0x70, VK_SCRLK = 0x91, VK_MUTE = 0xAD, VK_VOLDOWN = 0xAE, VK_VOLUP = 0xAF, VK_NEXT = 0xB0, VK_PREV = 0xB1,
    VK_PLAY = 0xB3,
};

constexpr size_t kMaxSwipePts = 2048;
constexpr size_t kMaxTrailPts = 512;

bool ParseInt(const std::string& s, size_t offset, int& out) {
    if (offset >= s.size()) return false;
    size_t i = offset;
    bool neg = false;
    if (s[i] == '-') {
        neg = true;
        ++i;
    } else if (s[i] == '+') {
        ++i;
    }
    if (i >= s.size()) return false;
    int64_t val = 0;
    for (; i < s.size(); ++i) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c < '0' || c > '9') return false;
        val = val * 10 + (c - '0');
        if (val > 1000000000LL) return false;
    }
    out = static_cast<int>(neg ? -val : val);
    return true;
}

uint16_t Named(const std::string& a) {
    static const std::map<std::string, uint16_t> m = {
        {"back", VK_BACK}, {"enter", VK_ENTER}, {"space", VK_SPACE}, {"tab", VK_TAB}, {"esc", VK_ESC}, {"del", VK_DEL},
        {"left", VK_LEFT}, {"right", VK_RIGHT}, {"up", VK_UP}, {"down", VK_DOWN}, {"ins", VK_INS}, {"home", VK_HOME},
        {"end", VK_END}, {"pgup", VK_PGUP}, {"pgdn", VK_PGDN}, {"prtsc", VK_PRTSC}, {"scrlk", VK_SCRLK}, {"pause", VK_PAUSE}};
    if (auto it = m.find(a); it != m.end()) return it->second;
    if (a.size() >= 2 && a.size() <= 3 && a[0] == 'f') {
        int n = 0;
        if (ParseInt(a, 1, n) && n >= 1 && n <= 24) return uint16_t(VK_F1 + n - 1);
    }
    return 0;
}

// Fn + key (BetterFrame's FN): what the key does instead
uint16_t FnKey(const std::string& act) {
    static const std::map<std::string, uint16_t> m = {
        {"f1", VK_MUTE}, {"f2", VK_VOLDOWN}, {"f3", VK_VOLUP}, {"f4", VK_PREV}, {"f5", VK_PLAY}, {"f6", VK_NEXT},
        {"f12", VK_PRTSC}, {"del", VK_INS}, {"left", VK_HOME}, {"right", VK_END}, {"up", VK_PGUP}, {"down", VK_PGDN}};
    auto it = m.find(act);
    return it == m.end() ? 0 : it->second;
}

// The numpad with Num Lock off
uint16_t NumpadKey(const std::string& np) {
    static const std::map<std::string, uint16_t> m = {
        {"HOME", VK_HOME}, {"UP", VK_UP}, {"PAGEUP", VK_PGUP}, {"LEFT", VK_LEFT}, {"RIGHT", VK_RIGHT}, {"END", VK_END},
        {"DOWN", VK_DOWN}, {"PAGEDOWN", VK_PGDN}, {"INSERT", VK_INS}, {"DELETE", VK_DEL}};
    auto it = m.find(np);
    return it == m.end() ? 0 : it->second;
}

bool StartsWith(const std::string& s, const char* p) { return s.rfind(p, 0) == 0; }

Color Rgb(const Data::Rgba& c, float a = -1) { return {c[0] / 255.f, c[1] / 255.f, c[2] / 255.f, a >= 0 ? a : c[3] / 255.f}; }

float Luminance(const Color& c) { return c.r * 0.2126f + c.g * 0.7152f + c.b * 0.0722f; }

Color ContrastText(const Color& bg, const Color& preferred) {
    if (std::fabs(Luminance(bg) - Luminance(preferred)) >= 0.32f) return preferred;
    return Luminance(bg) < 0.45f ? Color(1, 1, 1, 1) : Color(18 / 255.f, 22 / 255.f, 30 / 255.f, 1);
}

struct LayoutSig {
    // What decides where the keys are and how many there are: a change drops every held key
    // and starts the layout fresh.
    std::string layout, page, lang, fmt, bar, bottom, lgroup;
    bool hasImeBadge = false;  // the PC's input method has a badge on the bar (the bar makes room for it)
    bool words = false, directVk = false;
    // What the bar shows, which is layout: the drawer's own button changes how many items are on
    // the strip, and the tooltips are localized text baked into the items at Layout() time, so the
    // language the UI is in has to be part of the signature too or a language switch would leave
    // the old one on the bar until something else moved.
    bool barMore = false;
    std::string uiLang;
    int lpage = 0, ecat = 0, epage = 0, etone = 0;
    size_t efavSize = 0, erecentSize = 0;
    uint64_t emojiListVersion = 0;
    // What only changes how it looks: nothing held or in progress is dropped for these.
    std::string theme, ime;  // ime: the badge the PC's input method shows on the bar, "" for none
    bool swipe = false, curved = false, panel = false;

    // UX P2-7: uiLang belongs to STYLE, not geometry, and used to be in the list below. The two
    // branches differ in exactly one way (Keyboard::SizeFor): !sameGeometry runs CancelSlot for
    // both hands and ResetTransientMods over caps/locks/shift/ctrl/altm/meta/fn before it relays
    // out, while !sameStyle only relays out. So switching the UI language - which changes nothing
    // about where any key is, only what the localized bar tips say - used to throw away every
    // held modifier, with the keycap still lit under the user's finger and the next letter coming
    // out unshifted. What the language really changes is drawn text, which is what sameStyle's
    // branch re-does: Layout() re-runs, so the tips are re-measured and re-wrapped, and m_st is
    // left alone.
    bool sameGeometry(const LayoutSig& o) const {
        return hasImeBadge == o.hasImeBadge && words == o.words && directVk == o.directVk &&
               barMore == o.barMore && lpage == o.lpage &&
               ecat == o.ecat && epage == o.epage && etone == o.etone && efavSize == o.efavSize &&
               erecentSize == o.erecentSize && emojiListVersion == o.emojiListVersion && layout == o.layout &&
               page == o.page && lang == o.lang && fmt == o.fmt && bar == o.bar && bottom == o.bottom &&
               lgroup == o.lgroup;
    }
    // The settings that change only how the keyboard looks. This body is pinned verbatim by
    // tools/test-headset-layer-contracts.py's keyboard_ime_badge contract (line 788), and its
    // imeBadgeLabelNotRefreshed mutation deletes `&& ime == o.ime;` from the first occurrence of
    // it in this file to prove the badge still forces a relayout - so it stays exactly as it is.
    bool sameVisualStyle(const LayoutSig& o) const {
        return swipe == o.swipe && curved == o.curved && panel == o.panel && theme == o.theme && ime == o.ime;
    }
    // UX P2-7: the UI language is style as well - it changes what the bar's localized tips SAY,
    // not where any key sits - so it belongs here and not in sameGeometry above, whose branch runs
    // CancelSlot for both hands and ResetTransientMods over caps/locks/shift/ctrl/altm/meta/fn.
    // With uiLang in the geometry signature, switching the UI language dropped every held
    // modifier, with the keycap still lit under the user's finger and the next letter coming out
    // unshifted. It cannot simply be appended to sameVisualStyle's return, because that body is
    // the pinned one, hence the two-level split. Keyboard::Size's `else if (!sameStyle)` branch
    // re-runs Layout() without touching m_st, which is exactly what a language change needs: the
    // tips are re-measured and re-wrapped, and what is held carries on.
    bool sameStyle(const LayoutSig& o) const { return sameVisualStyle(o) && uiLang == o.uiLang; }
};

struct KbRuntimeCache {
    const Keyboard* owner = nullptr;
    bool hasCapsKey = false;
    bool palReady = false;
    bool hasOutline = false;
    bool lightTheme = false;
    Color colKey, colMod, colBar, colOn, colGo, colRec, colAccent, colText, colSub, colOutline;
    LayoutSig sig;
    bool sigValid = false;
    size_t previewN[2] = {0, 0};
};

KbRuntimeCache g_kbCache;

}  // namespace

const std::vector<std::string>& Keyboard::ThemeNames() { return Data::Get().ThemeOrder(); }

Keyboard::~Keyboard() {
    Shutdown();
    {
        std::lock_guard<std::mutex> l(m_warmLock);
        m_warmStop = true;
    }
    m_warmCv.notify_one();
    if (m_warmThread.joinable()) m_warmThread.join();
    if (g_kbCache.owner == this) g_kbCache = {};
}

void Keyboard::Shutdown() {
    m_icons.Destroy();
    m_emoji.Destroy();
    m_emojiLoaded = false;
}

bool Keyboard::Init(const Assets& assets, Output out) {
    m_assets = &assets;
    m_out = std::move(out);
    if (!Data::Get().Load(assets)) return false;
    m_decoder = std::make_unique<Decoder>(assets);
    m_clicks.Load(assets);
    LoadImages(assets);
    ConfChanged();
    Layout();
    WarmSwipe();
    return true;
}

void Keyboard::ConfChanged() {
    Data& d = Data::Get();
    if (!d.HasLang(m_conf.lang)) m_conf.lang = "en-US";
    m_conf.scale = std::clamp(std::isfinite(m_conf.scale) ? m_conf.scale : d.scale, 0.25f, 2.0f);
    const bool langChanged = m_st.lang != m_conf.lang;
    m_st.layout = m_conf.layout;
    m_st.lang = m_conf.lang;
    m_st.fmt = m_conf.fmt;
    m_st.barpos = m_conf.bar;
    m_st.bottomrow = m_conf.bottom;
    m_st.swipe = m_conf.swipe;
    m_st.words = m_conf.words;
    m_st.curved = m_conf.curved;
    m_st.panel = m_conf.panel;
    m_st.etone = m_conf.tone;
    m_st.erecent = m_conf.recent;
    m_st.efav = m_conf.fav;
    if (langChanged) {  // a new language: the accent layer and the word being composed are of the old one
        m_st.alt = -1;
        m_swipeProbe = false;  // so is a swipe-availability probe that has not answered yet
        ClearComposition();
    }
    m_clicks.SetOpen(m_visible && m_conf.sound != "off");
    ++m_emojiListVersion;
    m_layoutKey.clear();
    m_visualDirty = true;
}

void Keyboard::Save() {
    m_conf.layout = m_st.layout;
    m_conf.lang = m_st.lang;
    m_conf.fmt = m_st.fmt;
    m_conf.swipe = m_st.swipe;
    m_conf.words = m_st.words;
    m_conf.curved = m_st.curved;
    m_conf.panel = m_st.panel;
    m_conf.tone = m_st.etone;
    if (m_out.saved) m_out.saved();
}

void Keyboard::ClearComposition() {
    m_romajiBuf.clear();
    m_units.clear();
    m_composed.clear();
    m_curWord.clear();
    m_wordMode = "type";
    m_lastSwipe.clear();
    m_previewWord.clear();
    m_wordList.clear();
    m_wordSel = -1;
    m_wordsDue = false;
    m_autoSpace = false;
    m_afterLetter = false;
}

void Keyboard::CancelSlot(int sl) {
    if (sl < 0 || sl >= 2) return;
    Slot& s = m_slots[sl];
    s.hover = s.held = s.ehold = s.flick = -1;
    s.eholdDone = false;
    s.pressedUntil = 0.0f;
    s.swipe.reset();
    if (g_kbCache.owner == this) g_kbCache.previewN[sl] = 0;
}

void Keyboard::CancelAllInput() {
    for (int s = 0; s < 2; s++) CancelSlot(s);
    m_st.locks.clear();
    kb::ResetTransientMods(m_st.caps, m_st.locks, m_st.shift, m_st.ctrl, m_st.altm, m_st.meta, m_st.fn, m_shiftTyped);
    m_repeat.reset();
    m_shiftLock.reset();
    m_st.alt = -1;
    ClearComposition();
    m_visualDirty = true;
}

void Keyboard::SetVisible(bool visible) {
    if (visible == m_visible) return;
    m_visible = visible;
    m_clicks.SetOpen(visible && m_conf.sound != "off");
    if (visible) m_visualDirty = true;
    if (!visible) CancelAllInput();
}

void Keyboard::SetDirectVk(bool on) {
    if (m_directVk == on) return;
    m_directVk = on;
    m_layoutKey.clear();
    m_visualDirty = true;
    CancelAllInput();
}

bool Keyboard::DirectVkActive() const {
    if (!m_directVk) return false;
    const Lang& lang = Data::Get().Language(m_st.lang);
    return !lang.romaji && lang.ime.empty();
}

Pose Keyboard::PlaceInFront(const Pose& head, const Pose* below, float belowHeightM, float gapM) const {
    const Data& d = Data::Get();
    Vec3 fwd = head.Forward();
    // The same hysteresis state the dock and the other panels read. A plain > 0.25f test here
    // used to disagree with them inside the [0.25, 0.40] deadband, which put the keyboard and
    // the dock in two different frames: they overlapped and faced each other at odd angles.
    const bool steep = UpdateSteepHysteresis(std::fabs(fwd.y), SharedPlaceSteep());
    // The roll half of the posture test, shared with the window manager so the keyboard and the
    // panels cannot disagree about it. Lying on a side the eyes look level, `steep` stays false,
    // and the keyboard used to be placed against the world's up: its text lay turned 90 degrees
    // across the view, and reading it meant twisting the neck.
    const bool reclined = UpdateSharedPlaceReclined(HeadUpDotWorldUp(head.orientation));
    const bool headFrame = PlaceInHeadFrame(steep, reclined);
    if (!headFrame) fwd.y = 0;
    fwd = Normalize(fwd);
    // The head's up, so nothing is sideways against a rolled head and the drop goes toward the
    // lap the user actually has rather than toward the floor.
    const Vec3 up = headFrame ? Normalize(head.orientation.Rotate({0, 1, 0})) : Vec3{0, 1, 0};
    // Rolled over but looking level gets its own numbers: data.json's `drop` was tuned for a desk,
    // where down is toward the lap. Along the head's up it is sideways, and 0.68 m of sideways
    // hangs the keyboard clear of a body that has no desk under it. A steep gaze keeps the tuned
    // placement either way, so looking up at a ceiling behaves exactly as it did.
    const bool rolledLevel = reclined && !steep;
    const float distance = rolledLevel ? Data::kReclinedDistanceM : d.distance;
    const float drop = rolledLevel ? Data::kReclinedDropM : d.drop;
    const float tiltDeg = rolledLevel ? Data::kReclinedTiltDeg : d.tilt;
    Pose p;
    p.position = head.position + fwd * distance - up * drop;
    auto orientForPos = [&](const Vec3& pos) {
        if (headFrame) {
            // Reclining, lying down or rolled onto a side: face the eyes with head-aligned up,
            // then lean top away.
            const Quat facing = WindowManager::FaceTowards(pos, head.position, &head.orientation);
            const float lean = tiltDeg * kPi / 180;
            const Quat a = facing * Quat::AxisAngle({1, 0, 0}, lean), b = facing * Quat::AxisAngle({1, 0, 0}, -lean);
            return Dot(a.Rotate({0, 1, 0}), fwd) > Dot(b.Rotate({0, 1, 0}), fwd) ? a : b;
        }
        // upright and facing you, then turned to face the eyes from below and leaning back slightly
        const Quat upright = WindowManager::FaceTowards(pos, {head.position.x, pos.y, head.position.z});
        const float actualDrop = std::max(0.f, head.position.y - pos.y);
        const float horizDist = std::max(0.1f, Length(Vec3{pos.x - head.position.x, 0, pos.z - head.position.z}));
        const float lean = std::atan2(actualDrop, horizDist) + tiltDeg * kPi / 180;
        // the way that leans its top away: the top edge (+y) moves away from the eyes
        const Quat a = upright * Quat::AxisAngle({1, 0, 0}, lean), b = upright * Quat::AxisAngle({1, 0, 0}, -lean);
        const Vec3 away = Normalize(Vec3{fwd.x, 0, fwd.z});
        return Dot(a.Rotate({0, 1, 0}), away) > Dot(b.Rotate({0, 1, 0}), away) ? a : b;
    };
    p.orientation = orientForPos(p.position);
    if (!below) return p;
    // Stay clear of the panel above: push the keyboard down along `up` until its top edge is at
    // least `gapM` under that panel's bottom edge, measured from the eye. Solved in closed form
    // rather than nudged, so it holds whatever the keyboard's size or the other panel's height.
    const float kbHeightM = m_widthM * (m_W > 0 ? m_H / m_W : 0.4375f);
    const Vec3 topEdge = p.position + p.orientation.Rotate({0, 1, 0}) * (kbHeightM * 0.5f);
    const Vec3 otherBottom = below->position - below->orientation.Rotate({0, 1, 0}) * (belowHeightM * 0.5f);
    const Vec3 toTop = topEdge - head.position;
    const Vec3 toOther = otherBottom - head.position;
    // Angles below the eye's horizontal-forward line, in the placement frame.
    const float kbFwd = Dot(toTop, fwd), kbUp = Dot(toTop, up);
    const float otherFwd = Dot(toOther, fwd), otherUp = Dot(toOther, up);
    if (kbFwd <= 1e-4f || otherFwd <= 1e-4f) return p;  // behind or beside the eye: nothing to solve
    const float otherAngle = std::atan2(-otherUp, otherFwd);
    const float wantAngle = otherAngle + std::atan2(gapM, std::max(otherFwd, 1e-3f));
    const float haveAngle = std::atan2(-kbUp, kbFwd);
    if (haveAngle >= wantAngle || wantAngle >= kPi * 0.48f) return p;
    // Moving down by delta raises the angle to atan2(-(kbUp - delta), kbFwd).
    const float delta = kbUp + kbFwd * std::tan(wantAngle);
    if (!(delta > 0.f) || !std::isfinite(delta)) return p;
    p.position = p.position - up * delta;
    p.orientation = orientForPos(p.position);
    return p;
}

// ---------------------------------------------------------------------------------------
// Images: the icon sheet, and the emoji (loaded when they're first needed)
// ---------------------------------------------------------------------------------------

void Keyboard::LoadImages(const Assets& assets) {
    std::vector<uint8_t> file;
    int w = 0, h = 0;
    if (assets.Read("keyboard/icons.png", file)) {
        std::vector<uint8_t> px = DecodeImage(file, 4, w, h);
        // White icons: the clear pixels white too, so they don't darken the edges when scaled
        for (size_t i = 0; i + 3 < px.size(); i += 4) px[i] = px[i + 1] = px[i + 2] = px[i + 3] ? px[i] : 255;
        if (w > 0 && h > 0 && px.size() >= size_t(w) * size_t(h) * 4) UploadImageTexture(px.data(), w, h, 4, true, true, m_icons);
    }
    try {
        const auto j = nlohmann::json::parse(assets.ReadText("keyboard/icons.json"));
        m_iconsW = j["size"][0];
        m_iconsH = j["size"][1];
        m_iconSize = j["icon"];
        m_handleBox = j["handle"][0];
        m_handleMargin = j["handle"][1];
        for (auto& [k, v] : j["cells"].items()) m_iconCells[k] = {v[0], v[1], v[2], v[3]};
    } catch (const std::exception& e) {
        RC_LOGE("Keyboard: icons.json: %s", e.what());
    }
}

void Keyboard::LoadEmoji() {
    m_emojiLoaded = true;
    if (!m_assets) return;
    std::vector<uint8_t> color, alpha;
    int w = 0, h = 0, aw = 0, ah = 0;
    if (!m_assets->Read("keyboard/emoji-color.jpg", color) || !m_assets->Read("keyboard/emoji-alpha.png", alpha)) return;
    std::vector<uint8_t> px = DecodeImage(color, 4, w, h);
    const std::vector<uint8_t> a = DecodeImage(alpha, 1, aw, ah);
    if (w <= 0 || h <= 0 || aw != w || ah != h) return;
    const size_t n = size_t(w) * size_t(h);
    if (px.size() < n * 4 || a.size() < n) return;
    // The colour was saved on black: back to its own colour where it shows
    for (size_t i = 0; i < n; i++) {
        const int al = a[i];
        uint8_t* p = &px[i * 4];
        for (int c = 0; c < 3; c++) p[c] = al ? uint8_t(std::min(255, p[c] * 255 / al)) : 0;
        p[3] = uint8_t(al);
    }
    UploadImageTexture(px.data(), w, h, 4, true, true, m_emoji);
    m_emojiW = float(w);
    m_emojiH = float(h);
    try {
        const auto j = nlohmann::json::parse(m_assets->ReadText("keyboard/emoji.json"));
        for (auto& [k, v] : j["emoji"].items()) m_emojiCells[k] = {v[0], v[1], v[2], v[3]};
    } catch (const std::exception& e) {
        RC_LOGE("Keyboard: emoji.json: %s", e.what());
    }
}

// ---------------------------------------------------------------------------------------
// Layout (Renderer.layout)
// ---------------------------------------------------------------------------------------

Color Keyboard::Pal(const char* name, float alpha) const {
    auto it = m_pal.find(name);
    if (it == m_pal.end()) return {1, 1, 1, alpha >= 0 ? alpha : 1};
    return Rgb(it->second, alpha);
}

void Keyboard::Layout() {
    const Data& d = Data::Get();
    if (g_kbCache.owner != this) {
        g_kbCache = {};
        g_kbCache.owner = this;
    }
    if (m_palFor != m_conf.theme || !g_kbCache.palReady) {
        m_pal = d.Theme(m_conf.theme);
        m_palFor = m_conf.theme;
        g_kbCache.colKey = Pal("key");
        g_kbCache.colMod = Pal("mod");
        g_kbCache.colBar = Pal("bar");
        g_kbCache.colOn = Pal("on");
        g_kbCache.colGo = Pal("go");
        g_kbCache.colRec = Pal("rec");
        g_kbCache.colAccent = Pal("accent");
        g_kbCache.colText = Pal("text");
        g_kbCache.colSub = Pal("sub");
        g_kbCache.hasOutline = m_pal.count("outline") != 0;
        g_kbCache.colOutline = g_kbCache.hasOutline ? Pal("outline") : Color{0, 0, 0, 0};
        const Color colPanel = m_pal.count("panel") ? Pal("panel") : g_kbCache.colKey;
        g_kbCache.lightTheme = Luminance(colPanel) > 0.5f;
        g_kbCache.palReady = true;
    }
    m_st.barpos = m_conf.bar;
    m_st.bottomrow = m_conf.bottom;
    const bool mini = m_st.layout == "minimal";
    m_W = m_st.layout == "advanced" ? 2048 : 1600;  // the full-size keyboard is wider, kept sharp
    const float units = d.UnitsFor(m_st.layout, m_st.lang, m_st.fmt, m_st);
    const auto& pitch = mini ? d.pitchMinimal : m_st.layout == "advanced" ? d.pitchAdvanced : d.pitchFull;
    const float pw = pitch[0], ph = pitch[1];
    m_upx = m_W / (units + 0.4f);
    m_uph = m_upx * ph / pw;
    m_gap = m_upx * 0.1f;
    m_margin = m_upx * 0.2f;
    const std::vector<Row> abc = d.RowsFor(m_st.layout, "abc", m_st.lang, m_st.fmt, m_st);
    const int refRows = int(abc.size());
    g_kbCache.hasCapsKey = false;
    for (const Row& r : abc)
        for (const Key& k : r)
            if (k.act == "caps") {
                g_kbCache.hasCapsKey = true;
                break;
            }
    const std::vector<Row> rows = m_st.page == "abc" ? abc : d.RowsFor(m_st.layout, m_st.page, m_st.lang, m_st.fmt, m_st);
    // a page with more rows than the letters (Flick's digits, half-height and emoji pages with
    // its bottom row) makes room for all of them: the bar above and the handles below sit
    // clear of the page actually shown, whatever the layout's letter pages look like
    const int layoutRows = std::max(refRows, int(rows.size()));
    const float barH = m_uph * 0.6f;
    const bool showWords = m_st.words && !DirectVkActive();
    const float stripH = showWords ? m_uph * 0.62f : 0;
    // room above the keys for the letter bubbles, labels and messages (BetterFrame floats them above)
    m_top = m_uph * 1.25f;
    const float top = m_top + m_margin + stripH + (stripH > 0 ? m_gap : 0);
    m_stripY0 = m_top + m_margin;
    m_stripY1 = m_stripY0 + stripH;
    m_items.clear();
    float gridW = 0;
    for (const Row& r : abc) {
        float s = 0;
        for (const Key& k : r) s += k.w;
        gridW = std::max(gridW, s * m_upx);
    }
    m_gx0 = (m_W - gridW) / 2;
    m_gx1 = (m_W + gridW) / 2 - m_gap;
    const Row bar = m_st.barpos == "off" ? Row{} : d.BarItems(m_st);
    // every button as wide as it needs, the whole bar shrinking together if it's tight
    std::vector<float> need;
    for (const Key& k : bar) {
        const float factor = k.act == "ctrl-alt-del" ? 2.4f : (k.wide ? 1.9f : 1.12f);
        need.push_back(k.spacer ? barH * 0.7f * k.w : barH * factor + m_gap);
    }
    float total = 0;
    for (float n : need) total += n;
    const float sf = (m_gx1 - m_gx0 + m_gap) / std::max(1.f, total);
    m_barPx = barH * 0.4f * std::min(1.0f, sf);
    const bool below = m_st.barpos == "bottom";
    const float by = below ? top + layoutRows * m_uph + m_gap * 0.6f : top;
    float x = m_gx0;
    for (size_t i = 0; i < bar.size(); i++) {
        const float w = need[i] * sf;
        if (!bar[i].spacer) m_items.push_back({bar[i], x, by, x + w - m_gap, by + barH});
        x += w;
    }
    if (showWords && !m_st.mic) {  // the word bar: three spots to tap
        const float cw = (m_gx1 - m_gx0 + m_gap) / 3;
        for (int i = 0; i < 3; i++) {
            Key k;
            k.w = cw;
            k.bar = true;
            k.ghost = true;
            k.act = "sugg:" + std::to_string(i);
            const float sx = m_gx0 + i * cw;
            m_items.push_back({k, sx, m_stripY0, sx + cw - m_gap, m_stripY1});
        }
    }
    const float y0 = below || bar.empty() ? top : top + barH + m_gap * 1.6f;
    const float offset = m_st.page == "lang" || m_st.page == "fmt" ? (layoutRows - int(rows.size())) / 2.f
                                                                    : float(layoutRows - int(rows.size()));
    for (size_t i = 0; i < rows.size(); i++) {
        const float y = y0 + (float(i) + offset) * m_uph;
        float rw = 0;
        for (const Key& k : rows[i]) rw += k.w;
        float kx = (m_W - rw * m_upx) / 2;
        for (const Key& k : rows[i]) {
            const float w = k.w * m_upx;
            if (!k.spacer) {
                const float tall = k.tall ? m_uph : 0;  // numpad + and Enter span two rows
                m_items.push_back({k, kx, y, kx + w - m_gap, y + m_uph + tall - m_gap});
            }
            kx += w;
        }
    }
    const float gy = below && !bar.empty() ? by + barH + m_gap * 2.0f : y0 + layoutRows * m_uph + m_gap * 0.6f;
    // the bar you hold to move it: in the middle, under the keys; the corners resize and tilt it
    const float gcx = m_W / 2, rs = m_upx * 0.42f, gh = std::max(8.f, m_uph * 0.1f);
    const float gyc = gy - m_gap * 0.2f + (rs - gh) / 2;
    m_grab = {Key{}, gcx - m_upx * 1.6f, gyc, gcx + m_upx * 1.6f, gyc + gh};
    m_resize = {Key{}, m_gx1 - rs, gy - m_gap * 0.2f, m_gx1, gy - m_gap * 0.2f + rs};
    const float lx0 = m_W - m_gx1;
    m_rotate = {Key{}, lx0, gy - m_gap * 0.2f, lx0 + rs, gy - m_gap * 0.2f + rs};
    m_H = std::max(m_grab.y1, m_resize.y1) + m_margin * 0.6f;
    m_widthM = m_W / m_upx * pw * m_conf.scale;  // (resizing by hand changes the scale; see SizeWindow)
    // the backdrop: around every key and handle
    if (!m_items.empty()) {
        const float pad = std::max(10.f, m_items[0].H() * 0.28f);
        float x0 = 1e9f, yy0 = 1e9f, x1 = -1e9f, y1 = -1e9f;
        auto take = [&](const Item& b) {
            x0 = std::min(x0, b.x0);
            yy0 = std::min(yy0, b.y0);
            x1 = std::max(x1, b.x1);
            y1 = std::max(y1, b.y1);
        };
        for (const Item& it : m_items) take(it);
        take(m_grab);
        take(m_resize);
        take(m_rotate);
        if (stripH > 0) take({Key{}, m_gx0, m_stripY0, m_gx1, m_stripY1});
        m_panel = {std::max(1.f, x0 - pad), std::max(m_top + 1, yy0 - pad), std::min(m_W - 2, x1 + pad),
                   std::min(m_H - 2, y1 + pad * 0.6f)};
    } else {
        m_panel = {};
    }
    m_pickCapDirty = true;
}

void Keyboard::SizeWindow(Window& w) {
    const int cw = int(m_W), ch = int(std::ceil(m_H));
    if (cw <= 0 || ch <= 0 || !(m_upx > 0.f)) return;
    // the resize corner sets the scale; the layout sets the rest
    const Data& d = Data::Get();
    const auto& pitch = m_st.layout == "minimal" ? d.pitchMinimal : m_st.layout == "advanced" ? d.pitchAdvanced : d.pitchFull;
    const float natural = m_W / m_upx * pitch[0];
    if (m_lastSetWidthM > 0 && std::fabs(w.widthM - m_lastSetWidthM) > 1e-4f) {  // resized by hand
        m_conf.scale = std::clamp(w.widthM / natural, 0.25f, 2.0f);
        m_widthM = natural * m_conf.scale;
        m_scaleDirty = true;
    } else if (m_scaleDirty) {
        m_scaleDirty = false;
        Save();
    }
    if (w.canvasW != cw || w.canvasH != ch || std::fabs(w.widthM - m_widthM) > 1e-4f) {
        const float oldH = w.HeightM();
        w.canvasW = cw;
        w.canvasH = ch;
        w.aspect = float(ch) / float(cw);
        w.widthM = m_widthM;
        w.minWidthM = natural * 0.25f;
        w.maxWidthM = natural * 2.0f;
        // the top edge stays where it is
        w.pose.position = w.pose.position + w.pose.orientation.Rotate({0, (oldH - w.HeightM()) / 2, 0});
    }
    m_lastSetWidthM = w.widthM;
    w.rtScale = 1.0f;  // BetterFrame's own pixels
    w.curveRadius = m_st.curved ? 0.95f : 0;
}

HitZone Keyboard::ZoneAt(Vec2 p) const {
    auto in = [&](const Item& b, float pad) { return p.x >= b.x0 - pad && p.x <= b.x1 + pad && p.y >= b.y0 - pad && p.y <= b.y1 + pad; };
    const float pad = m_gap;
    if (in(m_grab, pad * 1.5f)) return HitZone::Handle;
    if (in(m_resize, pad)) return HitZone::ResizeRight;
    if (in(m_rotate, pad)) return HitZone::Tilt;
    if (p.x >= m_panel.x0 && p.x <= m_panel.x1 && p.y >= m_panel.y0 && p.y <= m_panel.y1) return HitZone::Content;
    return HitZone::None;  // the clear space around it: the ray goes on to what's behind
}

// ---------------------------------------------------------------------------------------
// Drawing (Renderer._draw, draw_keys and the overlays)
// ---------------------------------------------------------------------------------------

void Keyboard::DrawText(UiRenderer& R, const std::string& text, float x, float y, float px, const Color& c, bool left,
                        Face face) {
    // Pillow's anchors: "mm" centred, "lm" left; middle is halfway between ascender and descender
    px = std::floor(px);
    const Font& f = R.Fonts();
    const float asc = f.Ascent(px, face), desc = f.Descent(px, face);
    const float topY = y + (desc - asc) / 2;
    if (left) R.Text(text, x, topY, px, c, face, Align::Left);
    else R.Text(text, x, topY, px, c, face, Align::Center);
}

float Keyboard::FitFont(UiRenderer& R, const std::string& text, float px, float maxW, Face face) {
    px = std::floor(px);
    while (px > 10 && R.Measure(text, px, face) > maxW) px -= 2;
    return px;
}

void Keyboard::DrawIcon(UiRenderer& R, const std::string& kind, float cx, float cy, float s, const Color& c) {
    auto it = m_iconCells.find(kind);
    if (it == m_iconCells.end() || !m_icons.id || m_iconsW <= 0 || m_iconsH <= 0) return;
    s = std::floor(s);
    const auto& [x, y, w, h] = it->second;
    if (w <= 0 || h <= 0) return;
    R.ImageRegion(m_icons.id, {std::round(cx - s / 2), std::round(cy - s / 2), s, s * h / w}, x / m_iconsW, y / m_iconsH,
                  (x + w) / m_iconsW, (y + h) / m_iconsH, c);
}

void Keyboard::DrawEmoji(UiRenderer& R, const std::string& e, float cx, float cy, float size) {
    if (!m_emojiLoaded) LoadEmoji();
    auto it = m_emojiCells.find(e);
    if (it == m_emojiCells.end() || !m_emoji.id || m_emojiW <= 0 || m_emojiH <= 0) {
        DrawText(R, e, cx, cy, size * 0.8f, Pal("text"));  // no picture: as text, like BetterFrame without the font
        return;
    }
    const auto& [x, y, w, h] = it->second;
    if (w <= 0 || h <= 0) {
        DrawText(R, e, cx, cy, size * 0.8f, Pal("text"));
        return;
    }
    const float sc = size / std::max(w, h);
    const float dw = std::max(1.f, std::round(w * sc)), dh = std::max(1.f, std::round(h * sc));
    R.ImageRegion(m_emoji.id, {std::floor(cx - dw / 2), std::floor(cy - dh / 2), dw, dh}, x / m_emojiW, y / m_emojiH,
                  (x + w) / m_emojiW, (y + h) / m_emojiH);
}

void Keyboard::OpenPicker(const std::string& page) {
    const Data& d = Data::Get();
    m_st.alt = -1;
    m_visualDirty = true;
    if (page == "fmt") {
        if (d.CanReformat(m_st.lang)) m_st.page = "fmt";
        else Flash(d.Language(m_st.lang).name + " keeps its own layout");
        return;
    }
    m_st.page = "lang";
    m_st.lgroup.clear();
    const std::string cur = m_st.lang.substr(0, m_st.lang.find('-'));
    const auto& groups = d.Groups();
    for (size_t i = 0; i < groups.size(); i++)
        if (groups[i].key == cur) m_st.lpage = int(i) / (Data::kLangCols * Data::kLangRows);
}

void Keyboard::ResetPlace() {
    m_conf.scale = Data::Get().scale;
    m_layoutKey.clear();
    Save();
    if (m_out.recenter) m_out.recenter();
}

void Keyboard::Draw(UiRenderer& R, float now) {
    if (m_st.panel) {  // a slightly see-through back behind the keys
        const float pad = m_items.empty() ? 10 : std::max(10.f, m_items[0].H() * 0.28f);
        const float a = std::clamp(m_conf.backdrop / 100.f, 0.f, 1.f);
        const Rect r{m_panel.x0, m_panel.y0, m_panel.x1 - m_panel.x0, m_panel.y1 - m_panel.y0};
        const bool lightTheme = g_kbCache.owner == this && g_kbCache.palReady
                                    ? g_kbCache.lightTheme
                                    : Luminance(m_pal.count("panel") ? Pal("panel") : Pal("key")) > 0.5f;
        const Color panelRim = lightTheme ? Color(15 / 255.f, 23 / 255.f, 42 / 255.f, 36 / 255.f)
                                          : Color(1, 1, 1, 30 / 255.f);
        R.RectBorder(r, Pal("panel", a), pad * 1.6f, panelRim, 2);
    }
    // the language picker: one text size for every name, so the grid looks even
    // (worked out once per layout, not on every frame)
    if (m_pickCapDirty) {
        std::vector<float> sizes;
        float hh = 1e9f, ww = 1e9f;
        for (const Item& it : m_items)
            if (it.k.pick) {
                hh = std::min(hh, it.H());
                ww = std::min(ww, it.W());
            }
        for (const Item& it : m_items)
            if (it.k.pick) sizes.push_back(FitFont(R, it.k.label, hh * 0.4f, ww - hh * 0.4f));
        std::sort(sizes.begin(), sizes.end());
        if (!sizes.empty()) m_pickCap = sizes[sizes.size() / 4];  // what nearly every name fits at
        m_pickCapDirty = false;
    }
    DrawKeys(R);
    const Item& g = m_grab;
    R.RectFill({g.x0, g.y0, g.W(), g.H()}, Pal("grab"), g.H() / 2);
    // the corner handles: resize (bottom right) and tilt (bottom left)
    if (m_icons.id && m_iconsW > 0 && m_iconsH > 0 && m_handleBox > 0) {
        for (const Item* h : {&m_resize, &m_rotate}) {
            auto it = m_iconCells.find(h == &m_resize ? "resize" : "rotate");
            if (it == m_iconCells.end()) continue;
            const float s = h->W() / m_handleBox, m = m_handleMargin * s;
            const auto& [x, y, w, hh] = it->second;
            R.ImageRegion(m_icons.id, {h->x0 - m, h->y0 - m, h->W() + 2 * m, h->H() + 2 * m}, x / m_iconsW, y / m_iconsH,
                          (x + w) / m_iconsW, (y + hh) / m_iconsH, Pal("grab"));
        }
    }
    if (m_stripY1 > m_stripY0)  // the word bar
        R.RectFill({m_gx0, m_stripY0, m_gx1 - m_gx0, m_stripY1 - m_stripY0}, Pal("strip"), (m_stripY1 - m_stripY0) * 0.35f);
    DrawOverlays(R, now);
}

void Keyboard::DrawKeys(UiRenderer& R) {
    const Data& d = Data::Get();
    const Lang& lang = d.Language(m_st.lang);
    const bool up = m_st.shift != m_st.caps;
    const int alt = m_st.alt;
    const auto& layer = LayerMap();
    const bool cacheOk = g_kbCache.owner == this && g_kbCache.palReady;
    // (Shift stands in for Caps Lock only on a layout with no Caps key of its own, like Minimal)
    const bool capsOnShift = m_st.caps && !(g_kbCache.owner == this && g_kbCache.hasCapsKey);
    const Color colKey = cacheOk ? g_kbCache.colKey : Pal("key");
    const Color colMod = cacheOk ? g_kbCache.colMod : Pal("mod");
    const Color colBar = cacheOk ? g_kbCache.colBar : Pal("bar");
    const Color colOn = cacheOk ? g_kbCache.colOn : Pal("on");
    const Color colGo = cacheOk ? g_kbCache.colGo : Pal("go");
    const Color colRec = cacheOk ? g_kbCache.colRec : Pal("rec");
    const Color colAccent = cacheOk ? g_kbCache.colAccent : Pal("accent");
    const Color colText = cacheOk ? g_kbCache.colText : Pal("text");
    const Color colSub = cacheOk ? g_kbCache.colSub : Pal("sub");
    const bool hasOutline = cacheOk ? g_kbCache.hasOutline : (m_pal.count("outline") != 0);
    const Color colOutline = cacheOk ? g_kbCache.colOutline : (hasOutline ? Pal("outline") : Color{0, 0, 0, 0});
    const bool lightTheme = cacheOk ? g_kbCache.lightTheme : (Luminance(m_pal.count("panel") ? Pal("panel") : colKey) > 0.5f);
    const Color lightHairline(15 / 255.f, 23 / 255.f, 42 / 255.f, 28 / 255.f);
    for (const Item& it : m_items) {
        const Key& k = it.k;
        if (k.ghost) continue;
        const float x0 = it.x0, y0 = it.y0, x1 = it.x1, y1 = it.y1;
        float h = std::min(y1 - y0, (x1 - x0) * 1.25f);
        if (k.tall) h = std::min(h, m_uph - m_gap);  // tall keys keep normal-size text
        // Shift on for the next key (one tap, or held) reads differently from a locked Caps Lock:
        // lighter fill with an accent rim, against the full lit colour and the wide lock bar.
        const bool shiftArmed = k.act == "shift" && m_st.shift && !capsOnShift;
        const bool lockedOn = (k.act == "caps" && m_st.caps) || (k.act == "shift" && capsOnShift);
        const bool lit = lockedOn || (k.act == "shift" && m_st.shift) || (k.act == "ctrl" && m_st.ctrl) ||
                         (k.act == "alt-mod" && m_st.altm) || (k.act == "fn" && m_st.fn) || (k.act == "super" && m_st.meta) ||
                         (k.act == "numlock" && m_st.numlock) || (k.altkey && alt >= 0);
        // Fn on Minimal: the digits on the letters' keys do what F1–F12 do (Press maps them the same way)
        const bool fnKnown = m_st.fn && d.HasFn(k.act);
        uint16_t minimalFnVk = 0;
        if (!fnKnown && m_st.fn && m_st.layout == "minimal") {
            const std::string* digitKey = k.ch ? &*k.ch : k.ins ? &*k.ins : k.sym ? &(*k.sym)[0] : nullptr;
            if (digitKey && digitKey->size() == 1) {
                const char digit = (*digitKey)[0];
                minimalFnVk = ResolveMinimalFnKey(digit);
            }
        }
        const bool fnOn = fnKnown || minimalFnVk != 0;
        const bool accented = (k.ch && layer.count(*k.ch)) || fnOn;
        const Color fc = k.rec ? colRec
                         : (k.bar && k.on) ? colOn
                         : k.bar ? colBar
                         : k.go ? colGo
                         : shiftArmed ? (k.mod ? colMod : colKey)
                         : lit ? colOn
                         : accented ? colAccent
                         : k.mod ? colMod
                                 : colKey;
        const Color text = ContrastText(fc, colText);
        const Rect box{x0, y0, x1 - x0, y1 - y0};
        if (hasOutline) R.RectBorder(box, fc, h * 0.2f, colOutline, std::max(1.f, std::floor(h * 0.04f)));
        else if (lightTheme) R.RectBorder(box, fc, h * 0.2f, lightHairline, 1.f);
        else R.RectFill(box, fc, h * 0.2f);
        if (shiftArmed)
            R.RectBorder(box, Color{0, 0, 0, 0}, h * 0.2f, colAccent, std::max(2.f, std::floor(h * 0.07f)));
        else if ((lit && (k.act == "ctrl" || k.act == "alt-mod" || k.act == "super" || k.act == "fn" ||
                          k.act == "caps" || k.act == "shift")) ||
                 (k.act == "ime" && k.on))
            R.RectBorder(box, Color{0, 0, 0, 0}, h * 0.2f, colAccent, std::max(1.5f, std::floor(h * 0.05f)));
        if (m_st.locks.count(k.act) || (k.act == "caps" && m_st.caps) || (k.act == "shift" && capsOnShift)) {
            // locked on (a double tap): a short bar along the bottom, like a laptop's Caps Lock light;
            // Caps Lock's is the wider, brighter one
            const bool isCapsLock = (k.act == "caps" && m_st.caps) || (k.act == "shift" && capsOnShift);
            const float pad = h * (isCapsLock ? 0.17f : 0.22f), bh = h * (isCapsLock ? 0.1f : 0.06f);
            const float by = y1 - h * 0.14f - bh * 0.5f;
            R.RectFill({x0 + pad, by, x1 - x0 - 2 * pad, bh}, text, bh * 0.5f);
        }
        std::string label = k.label, sub;
        if (k.ch) {
            auto lc = layer.find(*k.ch);
            const std::string c = lc != layer.end() ? lc->second : *k.ch;
            label = d.Show(up ? d.Shifted(c, lang) : c);
            if (lang.romaji) sub = d.RomajiHint(*k.ch);  // the sound each key starts
        } else if (k.altkey) {  // the accent key shows the set it switches to next
            const int nxt = alt + 1;
            const std::string sample = nxt >= int(lang.layerSample.size()) ? "abc" : lang.layerSample[nxt];
            label = sample == "abc" ? sample : up ? d.Upper(sample, lang) : sample;
        } else if (k.sym) {
            label = m_st.shift ? (*k.sym)[1] : (*k.sym)[0];
            sub = m_st.shift ? (*k.sym)[0] : (*k.sym)[1];
            if (m_st.caps && !m_st.shift && d.IsAlpha(label)) label = d.Upper(label, lang);
            label = d.Show(label);
            sub = d.Show(sub);
        }
        if (!k.np.empty() && !m_st.numlock) label = k.nplabel.empty() ? k.label : k.nplabel;
        if (k.act == "shift" && capsOnShift && !lang.kana) label = "Caps";
        const float cx = (x0 + x1) / 2, cy = (y0 + y1) / 2;
        if (fnOn) {  // Fn is on: what this key does now
            const std::string name = fnKnown ? d.FnName(k.act) : "F" + std::to_string(minimalFnVk - kVkF1 + 1);
            DrawText(R, name, cx, cy, FitFont(R, name, h * 0.3f, (x1 - x0) * 0.86f), text);
        } else if (k.emoji) {
            DrawEmoji(R, k.label, cx, cy, h * (k.bar ? 0.7f : 0.74f));
        } else if (!k.icon.empty() && k.off && (k.icon == "left" || k.icon == "right")) {
            DrawIcon(R, k.icon, cx, cy, h * 0.5f, colSub);  // a page arrow with nowhere to go: dimmed
        } else if (!k.icon.empty()) {
            static const std::map<std::string, float> sizes = {
                {"mic", 0.72f}, {"sound", 0.64f}, {"panel", 0.74f}, {"globe", 0.64f}, {"preview", 0.68f}, {"words", 0.66f},
                {"search", 0.6f}, {"gear", 0.64f}, {"swipe", 0.7f}, {"curve", 0.7f}, {"emoji", 0.72f}, {"cut", 0.6f},
                {"copy", 0.6f}, {"paste", 0.6f}, {"undo", 0.6f}, {"selall", 0.72f}, {"recenter", 0.62f},
                {"lay-minimal", 1.6f}, {"lay-full", 1.6f}, {"lay-advanced", 1.6f}};
            auto sz = sizes.find(k.icon);
            const bool slashed = k.off && (k.icon == "curve" || k.icon == "panel");
            DrawIcon(R, slashed ? k.icon + "-off" : k.icon, cx, cy, h * (sz == sizes.end() ? 0.5f : sz->second), text);
        } else if (k.altkey) {
            DrawText(R, label, cx, cy, h * (label == "abc" ? 0.3f : 0.36f), text);
        } else if (k.pick) {  // most names share one size; a long one only shrinks itself
            DrawText(R, label, cx, cy, FitFont(R, label, m_pickCap, (x1 - x0) - h * 0.4f), text);
        } else if (k.bar && !k.sample.empty()) {  // the layout picker: its name, and its first letters underneath
            DrawText(R, label, cx, cy - h * 0.14f, FitFont(R, label, h * 0.34f, (x1 - x0) - h * 0.35f), text);
            DrawText(R, k.sample, cx, cy + h * 0.24f, FitFont(R, k.sample, h * 0.2f, (x1 - x0) * 0.8f),
                     k.on ? ContrastText(fc, Color(205 / 255.f, 222 / 255.f, 240 / 255.f, 1)) : colSub);
        } else if (k.bar) {
            // uiFace labels (the emoji tabs' localized empty-state rows) live in the UI atlas, not
            // the keycap one - measure and draw them there or CJK renders as nothing.
            const Face labelFace = k.uiFace ? Face::Medium : Face::Keys;
            const float px = k.fitlabel
                                 ? FitFont(R, label, h * 0.4f, (x1 - x0) - h * 0.35f, labelFace)
                                 : m_barPx;
            DrawText(R, label, cx, cy, px, text, false, labelFace);
        } else if ((k.mod || k.go) && !k.center) {
            // the left-aligned label of Shift / Ctrl / Tab / Enter: long names shrink to fit
            const float padL = h * 0.24f, maxW = std::max(10.f, (x1 - x0) - padL * 1.6f);
            DrawText(R, label, x0 + padL, cy, FitFont(R, label, h * 0.26f, maxW), text, true);
        } else if (k.center) {
            DrawText(R, label, cx, cy, FitFont(R, label, h * 0.32f, (x1 - x0) * 0.84f), text);
        } else {
            if (!sub.empty()) DrawText(R, sub, cx, cy - h * 0.22f, h * 0.19f, colSub);
            DrawText(R, label, cx, cy + h * (sub.empty() ? 0.03f : 0.12f), FitFont(R, label, h * (sub.empty() ? 0.35f : 0.3f), (x1 - x0) * 0.86f),
                     text);
        }
        if (k.fav && !fnOn && m_icons.id && m_iconsW > 0 && m_iconsH > 0) {  // one of your favorites: a small star in its corner
            auto st = m_iconCells.find("star");
            if (st != m_iconCells.end()) {
                const float r = h * 0.1f, s = r / 0.48f, sx = x1 - h * 0.17f, sy = y0 + h * 0.17f;
                const auto& [ix, iy, iw, ih] = st->second;
                R.ImageRegion(m_icons.id, {sx - s / 2, sy - s / 2, s, s}, ix / m_iconsW, iy / m_iconsH, (ix + iw) / m_iconsW,
                              (iy + ih) / m_iconsH, lightTheme ? colAccent : Color(1, 1, 1, 1));
            }
        }
    }
}

void Keyboard::DrawOverlays(UiRenderer& R, float now) {
    const Data& d = Data::Get();
    const bool lightTheme = g_kbCache.owner == this && g_kbCache.palReady
                                ? g_kbCache.lightTheme
                                : Luminance(m_pal.count("panel") ? Pal("panel") : Pal("key")) > 0.5f;
    bool swiping = false;
    for (Slot& s : m_slots)
        swiping = swiping || (s.swipe && !s.swipe->held && s.swipe->pts.size() > 1 && RealSwipe(*s.swipe));
    // the swipe line: a glowing stroke fading toward its tail, the last moment of the swipe only
    for (Slot& s : m_slots) {
        if (!s.swipe || s.swipe->held || s.swipe->pts.size() < 2 || !DrawSwipe(*s.swipe)) continue;
        const auto& pts = s.swipe->trail;
        if (pts.size() < 2) continue;
        const auto& tt = s.swipe->trailT;
        const size_t tCount = std::min(pts.size(), tt.size());
        size_t cut = pts.size() - 2;
        for (size_t i = 0; i < tCount; i++)
            if (now - tt[i] < 0.35f) {
                cut = i;
                break;
            }
        float need = KeyW() * 2.0f, got = 0;
        size_t i = pts.size() - 1;
        while (i > 0 && got < need) {
            got += std::hypot(pts[i].x - pts[i - 1].x, pts[i].y - pts[i - 1].y);
            i--;
        }
        const size_t start = std::min(std::min(cut, i), pts.size() - 2);
        const size_t count = pts.size() - start;
        for (size_t j = start; j + 1 < pts.size(); j++) {
            const float f = float(j - start + 1) / float(count - 1), v = 0.9f * std::pow(f, 1.5f);
            if (v < 6 / 255.f) continue;
            const Pt a = pts[j], b = pts[j + 1];
            const float segLen = std::hypot(b.x - a.x, b.y - a.y);
            if (!std::isfinite(segLen)) continue;
            const int steps = std::clamp(int(segLen / 9.f), 1, 64);
            for (int k = 0; k <= steps; k++) {
                const float x = a.x + (b.x - a.x) * k / steps, y = a.y + (b.y - a.y) * k / steps;
                if (lightTheme) {
                    R.Circle(x, y, 7, Pal("accent", v * 0.20f));
                    R.Circle(x, y, 3, Pal("accent", v * 0.72f));
                } else {
                    R.Circle(x, y, 7, Color(90 / 255.f, 160 / 255.f, 1, v * 0.12f));
                    R.Circle(x, y, 3, Color(235 / 255.f, 244 / 255.f, 1, v * 0.45f));
                }
            }
        }
    }
    // the word bar's words
    if (m_stripY1 > m_stripY0) {
        const float H = m_stripY1 - m_stripY0, cy = (m_stripY0 + m_stripY1) / 2, tw = m_gx1 - m_gx0;
        auto put = [&](std::string text, float cx, float cw, const Color& c, float size) {
            while (size > H * 0.25f && R.Measure(text, std::floor(size), Face::Keys) > cw * 0.9f) size *= 0.9f;
            while (Length(text) > 2 && R.Measure(text, std::floor(size), Face::Keys) > cw * 0.9f) {
                auto cs = Chars(text);
                if (cs.size() <= 2) break;
                cs.resize(cs.size() - 2);
                text.clear();
                for (auto& c2 : cs) text += c2;
                text += "…";
            }
            DrawText(R, text, cx, cy, size, c);
        };
        if (swiping) {
            if (!m_previewWord.empty()) {
                const float w = std::min(tw * 0.7f, R.Measure(m_previewWord, std::floor(H * 0.5f), Face::Keys) + H * 0.9f);
                const float cx = m_gx0 + tw / 2;
                const Color accent = Pal("accent");
                R.RectFill({cx - w / 2, m_stripY0 + H * 0.12f, w, H * 0.76f}, accent, H * 0.38f);
                put(m_previewWord, cx, tw * 0.6f, ContrastText(accent, Pal("text")), H * 0.5f);
            }
        } else {
            for (int i = 0; i < 3; i++) {
                const float x0 = m_gx0 + tw * i / 3, x1 = m_gx0 + tw * (i + 1) / 3;
                if (i && !m_wordList.empty())
                    R.RectFill({x0 - H * 0.05f, m_stripY0 + H * 0.28f, 1, H * 0.44f}, Pal("sub", 90 / 255.f));
                if (i < int(m_wordList.size())) {
                    const bool swipeSel = m_wordMode == "swipe" && i == m_wordSel;
                    if (swipeSel)
                        R.RectFill({x0 + H * 0.12f, m_stripY0 + H * 0.12f, x1 - x0 - H * 0.24f, H * 0.76f}, Pal("accent"), H * 0.38f);
                    else if (m_wordMode == "type" && i > 0)  // a suggestion, not the word typed: its own soft pill
                        R.RectFill({x0 + H * 0.16f, m_stripY0 + H * 0.18f, x1 - x0 - H * 0.32f, H * 0.64f}, Pal("mod", 0.55f), H * 0.32f);
                    const bool dim = m_wordMode == "type" && i == 0;
                    const Color wordCol = swipeSel ? ContrastText(Pal("accent"), Pal("text")) : Pal(dim ? "sub" : "text");
                    put(m_wordList[i], (x0 + x1) / 2, x1 - x0, wordCol, H * 0.48f);
                }
            }
        }
    }
    // under each hand: the key lights up, with its letter (or what an icon does) just above it
    for (int sl = 0; sl < 2; sl++) {
        Slot& s = m_slots[sl];
        if (s.hover < 0 || s.hover >= int(m_items.size())) continue;
        const Item& it = m_items[s.hover];
        if (it.k.ghost) {  // the word bar's empty spots: only a word that is there can be under the ray
            int slot = -1;
            if (it.k.act.rfind("sugg:", 0) != 0 || !ParseInt(it.k.act, 5, slot)) continue;
            if (swiping || slot < 0 || slot >= int(m_wordList.size())) continue;
        }
        const bool pressed = now < s.pressedUntil;
        const float tint = pressed ? 0.55f : 1.0f;
        const float kh = it.H(), lw = std::max(2.f, std::floor(kh * 0.03f));
        const Color glow = Pal("glow");
        // (BetterFrame lays a white of 34/255 over the key; blended in linear light, as here, this looks the same)
        const Color hoverFill = lightTheme ? Pal("accent", pressed ? 0.12f : 0.08f) : Color(tint, tint, tint, 0.025f);
        R.RectBorder({it.x0 + lw / 2, it.y0 + lw / 2, it.W() - lw, kh - lw}, hoverFill, kh * 0.2f,
                     Color(glow.r * tint, glow.g * tint, glow.b * tint, glow.a), lw);
        if (pressed)  // a clear press: an accent wash inside the rim, so a tap reads as done at a glance
            R.RectFill({it.x0 + lw * 2, it.y0 + lw * 2, it.W() - lw * 4, kh - lw * 4}, Pal("accent", 0.35f), kh * 0.16f);
        if (s.flick >= 0) continue;
        const Key& k = it.k;
        std::string text;
        if (k.ch || k.sym || k.ins) text = CharFor(k);
        if (!k.np.empty() && !m_st.numlock) text.clear();
        if (s.swipe || (k.emoji && k.tip.empty())) text.clear();  // the emoji itself is already big on the key
        const bool tip = !k.tip.empty();
        if (tip) text = m_conf.tips ? k.tip : "";
        else if (!m_conf.preview) text.clear();
        if (text.empty() || text == " ") continue;
        if (tip) {  // a small dark label above an icon, kept inside the keyboard's width
            // Every tip is localized, and the keyboard's own atlas carries only the characters
            // BetterFrame's keycaps need: a translated tip on Face::Keys comes out blank in CJK,
            // because ui_renderer.cpp has no fallback for a loaded face that lacks a glyph. So
            // tips always draw with the UI's face, whose atlas assets/ui/text.json covers all
            // seven of strings.cpp's tables - verified per key by tools/test-i18n-integrity.py.
            // (The old `k.bar ? Medium : Keys` split assumed every tooltip sat on a bar key; the
            // skin-tone hand is a plain Mod() key and its zh tip rendered empty, one of the r33
            // P1 regressions. Keycap LABELS still use Face::Keys - they are the atlas's own text
            // - except the rows that carry a localized sentence, which set Key::uiFace.)
            const Face tipFace = Face::Medium;
            const float th = kh * 0.85f, f = std::floor(th * 0.5f);
            const float w = R.Measure(text, f, tipFace) + th * 0.9f;
            const float bx = kb::ClampTooltipLeft((it.x0 + it.x1) / 2, w, m_W, 6.f);
            const float cx = bx + w / 2, cy = it.y0 - (th / 2 + kh * 0.18f);
            R.RectBorder({bx, cy - th / 2, w, th}, Color(12 / 255.f, 16 / 255.f, 22 / 255.f, 240 / 255.f), th * 0.45f,
                         Color(1, 1, 1, 50 / 255.f), std::max(1.f, th * 2 / 44));
            DrawText(R, text, cx, cy, f, Color(1, 1, 1, 1), false, tipFace);
        } else {  // the letter in a bubble just above the key, pointing at it
            const float bh = std::min(kh, it.W() * 1.4f) * 1.05f, bw = bh * 96 / 112;
            const float cx = (it.x0 + it.x1) / 2, cyb = it.y0 - (bh / 2 + kh * 0.04f);
            const float bx = cx - bw / 2, byy = cyb - bh / 2;
            const float tail = bh * 0.10f, body = bh - tail, r = bw * 0.24f, pad = bw * 0.05f;
            R.RectFill({bx + pad, byy + pad + 1, bw - 2 * pad, body - 2 * pad}, Color(0, 0, 0, 70 / 255.f), r);
            Data::Rgba kc = m_pal.count("key") ? m_pal.at("key") : Data::Rgba{42, 55, 69, 255};
            const Color bg(std::min(255, kc[0] + 22) / 255.f, std::min(255, kc[1] + 22) / 255.f, std::min(255, kc[2] + 22) / 255.f, 1);
            auto tc = m_iconCells.find("tail");
            if (tc != m_iconCells.end() && m_icons.id && m_iconsW > 0 && m_iconsH > 0) {
                const auto& [ix, iy, iw, ih] = tc->second;
                const float tw = tail * 2.2f;
                R.ImageRegion(m_icons.id, {cx - tw / 2, byy + body - pad - 1, tw, bh - (body - pad - 1) - 1}, ix / m_iconsW,
                              iy / m_iconsH, (ix + iw) / m_iconsW, (iy + ih) / m_iconsH, Pal("glow"));
            }
            R.RectBorder({bx + pad, byy + pad, bw - 2 * pad, body - 2 * pad}, bg, r, Pal("glow"), 2);
            DrawText(R, text, cx, byy + body / 2, FitFont(R, text, body * 0.5f, (bw - 2 * pad) * 0.72f), Pal("text"));
        }
    }
    // the flick guide: the kana around the key, the one you'd get lit
    for (Slot& s : m_slots) {
        if (s.flick < 0 || s.flick >= int(m_items.size())) continue;
        const Item& it = m_items[s.flick];
        std::vector<std::string> chars = it.k.flick;
        if (m_st.shift != m_st.caps)
            for (auto& c : chars) c = d.Upper(c, d.Language(m_st.lang));
        const float baseCell = std::min(it.W(), it.H()) * 1.05f, cx = (it.x0 + it.x1) / 2, cy = (it.y0 + it.y1) / 2;
        // the guide reaches 1.45 cells from the key's center in each direction: keep every cell on
        // the canvas (lifted off the bottom edge, and only shrunk if there is no room to lift it)
        float cell = baseCell, gyc = cy;
        if (const float over = gyc + 1.45f * cell + 4.f - m_H; over > 0) {
            const float lift = std::min(over, std::max(0.f, gyc - 1.45f * cell - 2.f));
            gyc -= lift;
            if (gyc + 1.45f * cell + 4.f > m_H) cell = std::max(4.f, (m_H - gyc - 4.f) / 1.45f);
        }
        cell = std::max(4.f, std::min({cell, (cx - 2.f) / 1.45f, (m_W - 2.f - cx) / 1.45f}));
        const int spots[5][2] = {{1, 1}, {0, 1}, {1, 0}, {2, 1}, {1, 2}};
        for (size_t i = 0; i < chars.size() && i < 5; i++) {
            const float x = cx + (spots[i][0] - 1.5f) * cell + cell * 0.05f, y = gyc + (spots[i][1] - 1.5f) * cell + cell * 0.05f;
            const float w = cell * 0.9f;
            R.RectFill({x + 2, y + 3, w, w}, Color(0, 0, 0, 90 / 255.f), cell * 0.18f);
            const Color cellFill = Pal(int(i) == s.flickDir ? "go" : "key");
            const Color cellRim = lightTheme ? Color(15 / 255.f, 23 / 255.f, 42 / 255.f, 48 / 255.f)
                                             : Color(1, 1, 1, 60 / 255.f);
            R.RectBorder({x, y, w, w}, cellFill, cell * 0.18f, cellRim, 2);
            DrawText(R, chars[i], x + w / 2, y + w / 2, cell * 0.55f, ContrastText(cellFill, Pal("text")));
        }
    }
    // a short message in a pop-up just above the keys
    if (!m_msg.empty() && now <= m_msgUntil && !m_items.empty()) {
        float top = 1e9f;
        for (const Item& it : m_items) top = std::min(top, it.y0);
        const float ph = m_uph * 0.62f, f = std::floor(ph * 0.42f), pad = ph * 0.42f;
        const float w = std::min(m_W * 0.82f, R.Measure(m_msg, f, Face::Keys) + pad * 2);
        const float cx = m_W / 2, cy = top - ph * 0.95f;
        const Color toastBg = lightTheme ? Pal("panel", 0.96f) : Color(16 / 255.f, 20 / 255.f, 27 / 255.f, 238 / 255.f);
        const Color toastRim = lightTheme ? Color(15 / 255.f, 23 / 255.f, 42 / 255.f, 44 / 255.f)
                                          : Color(1, 1, 1, 40 / 255.f);
        R.RectBorder({cx - w / 2, cy - ph / 2, w, ph}, toastBg, ph / 2, toastRim, std::max(1.f, ph * 2 / 96));
        DrawText(R, m_msg, cx - w / 2 + pad, cy, FitFont(R, m_msg, f, w - pad * 2), Pal("text"), true);
    }
}

// ---------------------------------------------------------------------------------------
// Every frame
// ---------------------------------------------------------------------------------------

void Keyboard::Build(UiRenderer& R, Window& w, float now) {
    m_now = now;
    Size(w);
    Input(w.hands, now);
    Timers(now);
    UpdateWords(now);
    Draw(R, now);
}

void Keyboard::SetPcImeState(ImeMode mode, const std::string& lang) {
    ImeState now;
    now.mode = mode;
    now.lang = lang;
    const ImeState before = m_st.ime;
    if (now == m_st.ime) return;
    m_st.ime = std::move(now);
    m_visualDirty = true;
    // What the bar shows and why it changed: the PC reports the window in front, or nothing (the PC is gone).
    const auto named = [](const ImeState& s) {
        return s.mode == ImeMode::Unknown ? std::string("unknown")
                                          : s.lang + (s.mode == ImeMode::Native ? " native" : " alphanumeric");
    };
    RC_LOGI("Keyboard: the PC's input method is now %s, was %s (bar badge '%s')", named(m_st.ime).c_str(),
            named(before).c_str(), ImeBadge(m_st.ime).c_str());
}

void Keyboard::Size(Window& w) {
    const bool directVk = DirectVkActive();
    const std::string ime = ImeBadge(m_st.ime);
    // The UI's language, because the bar's tooltips are localized text the layout bakes into the
    // items: switching language has to re-run Layout(), not just redraw.
    const std::string uiLang = rv::Language();
    const bool sameOwner = g_kbCache.owner == this && g_kbCache.sigValid && !m_layoutKey.empty();
    const LayoutSig cur{m_st.layout, m_st.page, m_st.lang, m_st.fmt, m_conf.bar, m_conf.bottom, m_st.lgroup,
                        !ime.empty(), m_st.words, directVk, m_st.barMore, uiLang, m_st.lpage, m_st.ecat, m_st.epage,
                        m_st.etone, m_st.efav.size(), m_st.erecent.size(), m_emojiListVersion, m_conf.theme, ime,
                        m_st.swipe, m_st.curved, m_st.panel};
    const bool sameGeom = sameOwner && g_kbCache.sig.sameGeometry(cur);
    const bool sameStyle = sameOwner && g_kbCache.sig.sameStyle(cur);
    bool relaid = false;
    if (!sameGeom) {
        // a new layout: no key is held across it
        for (int sl = 0; sl < 2; sl++) CancelSlot(sl);
        kb::ResetTransientMods(m_st.caps, m_st.locks, m_st.shift, m_st.ctrl, m_st.altm, m_st.meta, m_st.fn, m_shiftTyped);
        m_repeat.reset();
        m_shiftLock.reset();
        Layout();
        g_kbCache.sig = cur;
        g_kbCache.sigValid = true;
        m_layoutKey = "1";
        relaid = true;
    } else if (!sameStyle) {
        // only how it looks changed (theme, the PC's input method badge, a bar switch): what is
        // being typed or held carries on
        Layout();
        g_kbCache.sig = cur;
        relaid = true;
    }
    if (relaid) m_visualDirty = true;
    if (relaid && m_st.swipe && m_st.page == "abc") WarmSwipe();
    SizeWindow(w);
    if (m_swipeProbe) {  // the swipe button asked whether this language has a word list: the worker knows
        const Lang& lang = Data::Get().Language(m_st.lang);
        const std::string code = lang.code.substr(0, lang.code.find('-'));
        bool done = false, ok = false;
        {
            std::lock_guard<std::mutex> l(m_warmLock);
            done = m_warmDoneCode == code;
            ok = m_warmDoneOk;
        }
        if (!m_st.swipe || DirectVkActive() || !m_decoder || lang.kana || lang.romaji || !lang.ime.empty() || lang.flick) {
            m_swipeProbe = false;  // switched off, or no swipe for this language / mode
        } else if (done) {
            m_swipeProbe = false;
            if (!ok) Flash("Swipe typing isn't available for " + lang.name + " yet");
        }
    }
}

void Keyboard::SyncRedraw(Window& w, float now) {
    // Keep m_now current even while idle redraws are skipped so Flash() computes valid expiry times.
    m_now = now;
    bool dirty = m_visualDirty;
    m_visualDirty = false;
    if (m_conf.backdrop != m_lastBackdrop) {
        m_lastBackdrop = m_conf.backdrop;
        dirty = true;
    }
    if (!m_msg.empty() && now > m_msgUntil) {
        m_msg.clear();
        m_msgUntil = 0.f;
        dirty = true;
    }
    for (Slot& s : m_slots) {
        if (s.pressedUntil > 0.f && now >= s.pressedUntil) {
            s.pressedUntil = 0.f;
            dirty = true;
        }
    }
    if (m_repeat || m_shiftLock || m_wordsDue || m_slots[0].swipe || m_slots[1].swipe ||
        m_slots[0].ehold >= 0 || m_slots[1].ehold >= 0) {
        dirty = true;
    }
    if (dirty) w.needsRedraw = true;
}

int Keyboard::ItemAt(float x, float y) const {
    for (size_t i = 0; i < m_items.size(); i++) {
        const Item& it = m_items[i];
        if (x >= it.x0 && x <= it.x1 && y >= it.y0 && y <= it.y1) return int(i);
    }
    // a ray that falls in the gap between two keys lands on the nearest one, a little past the
    // edge: the panel is full of keys, and a point between them is still on the keyboard
    const float tol = m_gap * 0.55f;
    int best = -1;
    float bestD = tol * tol;
    for (size_t i = 0; i < m_items.size(); i++) {
        const Item& it = m_items[i];
        if (it.k.ghost) continue;
        const float dx = x < it.x0 ? it.x0 - x : x > it.x1 ? x - it.x1 : 0.f;
        const float dy = y < it.y0 ? it.y0 - y : y > it.y1 ? y - it.y1 : 0.f;
        const float d = dx * dx + dy * dy;
        if (d < bestD) {
            bestD = d;
            best = int(i);
        }
    }
    return best;
}

void Keyboard::Input(const PointerState* hands, float now) {
    if (!hands) return;
    for (int sl = 0; sl < 2; sl++) {
        const PointerState& p = hands[sl];
        Slot& s = m_slots[sl];
        const bool posFinite = std::isfinite(p.pos.x) && std::isfinite(p.pos.y);
        const int h = (p.hovering && posFinite) ? ItemAt(p.pos.x, p.pos.y) : -1;
        if (p.hovering && !p.pressed && posFinite) {
            if (s.flick >= 0 && s.flick < int(m_items.size())) {  // flicking: where the ray goes picks the kana
                const Item& it = m_items[s.flick];
                const float dx = p.pos.x - s.flickAt.x, dy = p.pos.y - s.flickAt.y;
                int dir = 0;
                if (std::hypot(dx, dy) >= std::max(it.W(), it.H()) * 0.22f) dir = std::fabs(dx) > std::fabs(dy) ? (dx < 0 ? 1 : 3) : (dy < 0 ? 2 : 4);
                if (dir >= int(it.k.flick.size())) dir = 0;
                s.flickDir = dir;
            } else if (s.swipe) {  // swiping: follow the ray
                Swipe& sw = *s.swipe;
                const Pt cur{p.pos.x, p.pos.y};
                if (sw.pts.empty() ||
                    (sw.pts.size() < kMaxSwipePts && std::hypot(cur.x - sw.pts.back().x, cur.y - sw.pts.back().y) >= 1.0f)) {
                    sw.pts.push_back(cur);
                }
                const Pt last = sw.trail.empty() ? cur : sw.trail.back();  // a steadied copy for drawing: no hand-shake zigzag
                sw.trail.push_back({last.x + (cur.x - last.x) * 0.45f, last.y + (cur.y - last.y) * 0.45f});
                sw.trailT.push_back(now);
                if (sw.trail.size() > kMaxTrailPts && sw.trail.size() == sw.trailT.size()) {
                    const size_t drop = sw.trail.size() - (kMaxTrailPts / 2);
                    sw.trail.erase(sw.trail.begin(), sw.trail.begin() + ptrdiff_t(drop));
                    sw.trailT.erase(sw.trailT.begin(), sw.trailT.begin() + ptrdiff_t(drop));
                }
                if (h >= 0 && h < int(m_items.size()) && m_items[h].k.ch &&
                    std::find(sw.keys.begin(), sw.keys.end(), h) == sw.keys.end())
                    sw.keys.push_back(h);
                s.hover = h;
            } else {
                s.hover = h;
            }
        } else if (!p.pressed) {
            s.hover = -1;  // the ray left the keyboard (or its position went bad): nothing under it, and a held key stops repeating
        }
        if (p.pressed) Pressed(sl, h, now);
        if (p.released ||
            kb::ShouldAutoReleaseMissingReleaseEvent(p.down, p.pressed, p.released,
                                                     s.held >= 0 || s.ehold >= 0 || s.flick >= 0 || bool(s.swipe))) {
            Release(sl, now);
        }
        if (!p.hovering && s.held < 0 && !s.swipe) s.hover = -1;
    }
}

void Keyboard::Pressed(int sl, int h, float now) {
    if (sl < 0 || sl >= 2) return;
    Slot& s = m_slots[sl];
    if (s.held >= 0 || s.swipe || s.ehold >= 0 || s.flick >= 0) Release(sl, now);  // the last press never let go: finish it first
    if (m_repeat && m_repeat->slot != sl) {
        // a new key pressed: the old one stops repeating, like a real keyboard (its own slot
        // stays as it is: what the other hand holds is its own)
        m_repeat.reset();
    }
    if (h < 0 || h >= int(m_items.size())) {
        s.hover = -1;
        return;
    }
    const Key k = m_items[h].k;
    s.hover = s.held = h;
    s.pressedUntil = now + 0.11f;
    if (k.isFlick) {  // nothing types yet: where the ray goes before letting go picks the kana
        s.flick = h;
        s.flickDir = 0;
        const Item& it = m_items[h];
        s.flickAt = {(it.x0 + it.x1) / 2, (it.y0 + it.y1) / 2};
        Sound(false);
    } else if (SwipeReady(k)) {
        // swipe typing: let go without sweeping and the letter types then; sweep and only the word is typed
        auto sw = std::make_unique<Swipe>();
        const Item& it = m_items[h];
        const Pt at{(it.x0 + it.x1) / 2, (it.y0 + it.y1) / 2};
        sw->start = h;
        sw->pts = {at};
        sw->trail = {at};
        sw->trailT = {now};
        sw->keys = {h};
        sw->t = now;
        sw->shift = m_st.shift;
        sw->caps = m_st.caps;
        sw->after = m_afterLetter;
        s.swipe = std::move(sw);
        if (g_kbCache.owner == this) g_kbCache.previewN[sl] = 0;
        Sound(false);
        // held still on this one letter a little longer than usual (0.6 s): that's holding the key
        const std::string text = RepeatText(k);
        if (!text.empty()) m_repeat.reset(new Repeat{sl, h, text, "", now + 0.6f, -1, true});
    } else if (m_st.page == "emoji" && k.emoji && k.ins) {
        // an emoji: let go and it types; hold it and it goes in (or out of) Favorites
        s.ehold = h;
        s.eholdT = now;
        s.eholdDone = false;
        Sound(false);
    } else {
        const uint16_t fnKey = m_st.fn ? FnKey(k.act) : 0;
        const bool modsBefore = m_st.ctrl || m_st.altm || m_st.meta || m_st.fn;
        // hold="shift" swaps the character just typed, so keep the one from before the press
        // (which uses up a one-shot Shift or accent); hold="repeat" reads after the press, so a
        // held letter repeats in the case it was typed in ("Aa..." not "AAAA")
        const std::string typedBefore = m_conf.hold == "shift" ? RepeatText(k) : std::string();
        Press(k);
        const std::string text = m_conf.hold == "shift" ? typedBefore : (modsBefore ? std::string() : RepeatText(k));
        if (k.act == "shift" && m_st.shift) m_shiftLock.reset(new ShiftLock{sl, h, now + 0.6f});  // hold Shift: Caps Lock
        if (Repeatable(k) || fnKey == VK_HOME || fnKey == VK_END || fnKey == VK_PGUP || fnKey == VK_PGDN || fnKey == VK_VOLUP ||
            fnKey == VK_VOLDOWN)
            m_repeat.reset(new Repeat{sl, h, text, fnKey ? std::to_string(fnKey) : "", now + 0.5f});
    }
}

void Keyboard::Release(int sl, float now) {
    if (sl < 0 || sl >= 2) return;
    Slot& s = m_slots[sl];
    if (s.ehold >= 0 && !s.eholdDone && s.ehold < int(m_items.size())) {  // an emoji tapped (not held): it types now
        const Key k = m_items[s.ehold].k;
        s.ehold = -1;
        Press(k, true);
    }
    s.ehold = -1;
    if (s.held >= 0 && s.held < int(m_items.size()) && m_items[s.held].k.act == "shift") {
        if (m_shiftTyped) {
            // let go of a Shift held while typing: it turns off, like a real keyboard
            m_shiftTyped = false;
            m_st.shift = false;
        }
    }
    s.held = -1;
    if (s.flick >= 0) FinishFlick(sl);
    if (s.swipe) FinishSwipe(sl, now);
    if (m_repeat && m_repeat->slot == sl) m_repeat.reset();
    if (m_shiftLock && m_shiftLock->slot == sl) m_shiftLock.reset();
}

void Keyboard::Timers(float now) {
    Repeat* r = m_repeat.get();
    if (r && (r->slot < 0 || r->slot >= 2)) {
        m_repeat.reset();
        r = nullptr;
    }
    Swipe* sw = r ? m_slots[r->slot].swipe.get() : nullptr;
    if (sw && !sw->held && RealSwipe(*sw)) {
        m_repeat.reset();  // it turned into a swipe: no repeating
        r = nullptr;
    }
    if (r && sw && !sw->held && now >= r->next && !HeldStill(*sw, r->item)) {
        m_repeat.reset();  // the ray has left the first letter: a slow swipe, not a held key
        r = nullptr;
    }
    if (r && now >= r->next) {  // hold a key to repeat it
        const Slot& s = m_slots[r->slot];
        if (r->item >= 0 && r->item < int(m_items.size()) && s.held == r->item && s.hover == r->item) {
            if (sw) sw->held = true;  // held still on one letter: that's repeating, not a swipe
            const Key k = m_items[r->item].k;
            if (!r->fn.empty()) {
                int vkInt = 0;
                if (ParseInt(r->fn, 0, vkInt) && vkInt > 0 && vkInt <= 0xFFFF && m_out.key) {
                    const uint16_t vk = uint16_t(vkInt);
                    m_out.key(vk, true);
                    m_out.key(vk, false);
                }
            } else if (!r->text.empty() && m_conf.hold == "shift") {
                // held: the capital (or the key's other character) instead, once
                std::string alt = HeldVariant(k, r->text);
                if (alt.empty()) alt = r->text;
                if (r->first) {
                    TypeChar(alt);
                    NoteWord(k, alt);
                    Sound(false);
                    m_lastPress = now;
                } else if (alt != r->text) {
                    Tap(VK_BACK, false, false);
                    TypeChar(alt);
                    NoteWordReplaceLast(alt);
                    Sound(false);
                }
                if (r->first || alt != r->text) m_lastChar = Length(alt) == 1 ? alt : "";
                if (m_st.shift) {
                    if (ShiftHeld()) m_shiftTyped = true;
                    else m_st.shift = false;
                }
                m_repeat.reset();
                r = nullptr;
            } else if (!r->text.empty()) {
                Sound(false);
                TypeChar(r->text);
                NoteWord(k, r->text);
                m_lastChar = Length(r->text) == 1 ? r->text : "";
                if (r->first) {  // a swipe-typing letter: its first one now, repeats after a moment
                    r->first = false;
                    r->next = now + 0.3f;
                    m_lastPress = now;
                    if (m_st.shift) {
                        if (ShiftHeld()) m_shiftTyped = true;
                        else m_st.shift = false;
                    }
                    // a one-shot Shift is used up by the first letter: keep repeating in that case ("Aaaa")
                    r->text = RepeatText(k);
                }
            } else {
                Press(k, true);
            }
            if (m_repeat && m_repeat->next <= now) {
                // held longer, faster: Backspace, Delete and the arrows accelerate, the rest keep a steady pace
                if (m_repeat->since < 0) m_repeat->since = now;
                const bool accelerates = k.act == "back" || k.act == "del" || k.act == "left" || k.act == "right";
                m_repeat->next = now + kb::RepeatInterval(now - m_repeat->since, accelerates);
            }
        } else {
            m_repeat.reset();
        }
    }
    for (Slot& s : m_slots) {  // an emoji held for half a second: Favorites
        if (s.ehold < 0 || s.eholdDone || now - s.eholdT < 0.55f) continue;
        s.eholdDone = true;
        if (s.hover != s.ehold || s.ehold >= int(m_items.size())) continue;  // (slid off it: nothing)
        const std::string v = m_items[s.ehold].k.ins.value_or("");
        if (v.empty()) continue;
        auto& favs = m_conf.fav;
        auto it = std::find(favs.begin(), favs.end(), v);
        const bool added = it == favs.end();
        if (added) {
            favs.insert(favs.begin(), v);
            if (favs.size() > 60) favs.resize(60);
        } else {
            favs.erase(it);
        }
        m_st.efav = favs;
        ++m_emojiListVersion;
        Save();
        Sound(true);
        Flash(added ? "Added to Favorites" : "Removed from Favorites", 1.5f);
    }
    if (m_shiftLock && now >= m_shiftLock->at) {
        const ShiftLock sl = *m_shiftLock;
        m_shiftLock.reset();
        if (sl.slot >= 0 && sl.slot < 2 && sl.item >= 0 && m_slots[sl.slot].held == sl.item &&
            m_slots[sl.slot].hover == sl.item && m_st.shift && !m_st.caps && !m_shiftTyped &&
            !(g_kbCache.owner == this && g_kbCache.hasCapsKey)) {  // (a layout with a Caps key of its own keeps hold-Shift a plain Shift)
            m_st.caps = true;  // Shift held: Caps Lock
            m_st.shift = false;
        }
    }
}

// ---------------------------------------------------------------------------------------
// What keys do (_press)
// ---------------------------------------------------------------------------------------

const std::map<std::string, std::string>& Keyboard::LayerMap() const {
    static const std::map<std::string, std::string> none;
    const Lang& lang = Data::Get().Language(m_st.lang);
    return m_st.alt >= 0 && m_st.alt < int(lang.layers.size()) ? lang.layers[m_st.alt] : none;
}

std::string Keyboard::CharFor(const Key& k) const {
    const Data& d = Data::Get();
    const Lang& lang = d.Language(m_st.lang);
    if (k.ch) {
        const auto& layer = LayerMap();
        auto it = layer.find(*k.ch);
        std::string c = it != layer.end() ? it->second : *k.ch;
        if (m_st.shift != m_st.caps) c = d.Shifted(c, lang);
        return d.Types(c);
    }
    if (k.sym) {
        if (m_st.shift) return d.Types((*k.sym)[1]);
        const std::string& a = (*k.sym)[0];
        return m_st.caps && d.IsAlpha(a) ? d.Upper(a, lang) : a;
    }
    return k.ins.value_or("");
}

bool Keyboard::Repeatable(const Key& k) const {
    return ((k.ch || k.sym || k.ins) && !k.emoji) || k.act == "back" || k.act == "del" || k.act == "left" || k.act == "right" ||
           k.act == "up" || k.act == "down" || k.act == "space" || k.act == "pgup" || k.act == "pgdn";
}

std::string Keyboard::HeldVariant(const Key& k, const std::string& typed) const {
    const Data& d = Data::Get();
    if (k.sym) {
        const std::string other = typed == (*k.sym)[0] ? (*k.sym)[1] : (*k.sym)[0];
        return d.Types(other);
    }
    if (Length(typed) == 1 && d.IsAlpha(typed)) {
        const std::string up = d.Shifted(typed, d.Language(m_st.lang));
        return up != typed ? up : d.LowerWord(typed);
    }
    return "";
}

std::string Keyboard::RepeatText(const Key& k) const {
    // typing straight to the PC repeats by pressing the key again; holding for the other
    // character still needs to know what was typed
    if (DirectVkActive() && m_conf.hold != "shift") return "";
    if (!k.np.empty() && !m_st.numlock) return "";
    const Lang& lang = Data::Get().Language(m_st.lang);
    if (m_st.ctrl || m_st.altm || m_st.meta || m_st.fn || lang.romaji || !lang.ime.empty()) return "";  // (a held key presses again instead)
    return CharFor(k);
}

bool Keyboard::LockTap(const std::string& name, bool on, float now) {
    // one tap is for the next key; a quick second tap locks it on; a tap while locked lets it go
    const bool quick = now - m_lockT[name] < 0.4f;
    m_lockT[name] = now;
    if (m_st.locks.count(name)) {
        m_st.locks.erase(name);
        return false;
    }
    if (on && quick) {
        m_st.locks.insert(name);
        return true;
    }
    return !on;
}

void Keyboard::ModsUsed() {
    if (!m_st.locks.count("fn")) m_st.fn = false;
    if (!m_st.locks.count("ctrl")) m_st.ctrl = false;
    if (!m_st.locks.count("alt-mod")) m_st.altm = false;
    if (!m_st.locks.count("super")) m_st.meta = false;
    if (m_st.shift && !m_st.caps) {
        if (ShiftHeld()) m_shiftTyped = true;
        else m_st.shift = false;
    }
}

bool Keyboard::ShiftHeld() const {
    return kb::IsShiftSlotHeld(m_slots, 2, [&](int itemIdx) {
        return itemIdx >= 0 && itemIdx < int(m_items.size()) && m_items[itemIdx].k.act == "shift";
    });
}

void Keyboard::Flash(const std::string& msg, float secs) {
    m_msg = msg;
    m_msgUntil = m_now + secs;
    m_visualDirty = true;
}

void Keyboard::Sound(bool big) {
    if (m_conf.sound != "off") m_clicks.Play(m_conf.sound, big);
}

void Keyboard::Tap(uint16_t vk, bool withMods, bool withShift, bool forceShift) {
    if (!m_out.key || vk == 0) return;
    uint16_t mods[4];
    int modCount = 0;
    if (withMods) {
        if (m_st.ctrl) mods[modCount++] = VK_CTRL;
        if (m_st.altm) mods[modCount++] = VK_ALT;
        if (m_st.meta) mods[modCount++] = VK_WIN;
    }
    if (forceShift || (withShift && m_st.shift)) mods[modCount++] = VK_SHIFT;
    for (int i = 0; i < modCount; i++) m_out.key(mods[i], true);
    m_out.key(vk, true);
    m_out.key(vk, false);
    for (int i = modCount - 1; i >= 0; i--) m_out.key(mods[i], false);
}

void Keyboard::Combo(std::initializer_list<uint16_t> keys) {
    if (!m_out.key) return;
    for (uint16_t k : keys) m_out.key(k, true);
    for (auto it = std::rbegin(keys); it != std::rend(keys); ++it) m_out.key(*it, false);
}

bool Keyboard::TapCharVk(const std::string& c, bool mods) {
    if (c.size() != 1) return false;
    uint16_t vk = 0;
    bool needShift = false;
    const char ch = c[0];
    if (ch >= 'a' && ch <= 'z') {
        vk = uint16_t('A' + (ch - 'a'));
    } else if (ch >= 'A' && ch <= 'Z') {
        vk = uint16_t(ch);
        needShift = !mods;
    } else if (ch >= '0' && ch <= '9') {
        vk = uint16_t(ch);
    } else if (ch == ' ') {
        vk = VK_SPACE;
    } else {
        static const struct { char ch; uint16_t vk; bool shift; } kPunct[] = {
            {',', 0xBC, false}, {'<', 0xBC, true},  {'.', 0xBE, false}, {'>', 0xBE, true},
            {'/', 0xBF, false}, {'?', 0xBF, true},  {';', 0xBA, false}, {':', 0xBA, true},
            {'\'', 0xDE, false},{'"', 0xDE, true},  {'[', 0xDB, false}, {'{', 0xDB, true},
            {']', 0xDD, false}, {'}', 0xDD, true},  {'\\', 0xDC, false},{'|', 0xDC, true},
            {'-', 0xBD, false}, {'_', 0xBD, true},  {'=', 0xBB, false}, {'+', 0xBB, true},
            {'`', 0xC0, false}, {'~', 0xC0, true},  {'!', '1', true},   {'@', '2', true},
            {'#', '3', true},   {'$', '4', true},   {'%', '5', true},   {'^', '6', true},
            {'&', '7', true},   {'*', '8', true},   {'(', '9', true},   {')', '0', true},
        };
        for (const auto& p : kPunct) {
            if (p.ch == ch) { vk = p.vk; needShift = p.shift; break; }
        }
    }
    if (!vk) return false;
    const bool pressShift = needShift || (mods && m_st.shift);
    // Keep modifier press order strictly CTRL -> ALT -> WIN -> SHIFT -> vk so Alt+Shift never fires.
    Tap(vk, true, false, pressShift);
    return true;
}

void Keyboard::TypeText(const std::string& s) {
    if (!s.empty() && m_out.text) m_out.text(s);
}

void Keyboard::TypeChar(const std::string& c) {
    // typing straight to the PC, a repeated or replaced character goes as its key press
    if (DirectVkActive() && c.size() == 1 && TapCharVk(c, false)) return;
    TypeText(c);
}

void Keyboard::ReplaceTyped(size_t n, const std::string& text) {
    for (size_t i = 0; i < n; i++) Tap(VK_BACK, false, false);
    TypeText(text);
}

void Keyboard::Press(const Key& k, bool quiet) {
    Data& d = Data::Get();
    const Lang& lang = d.Language(m_st.lang);
    m_prevAct = m_curAct;
    m_curAct = k.act;
    m_lastPress = m_now;
    if (!quiet) Sound(k.act == "space" || k.act == "enter");
    const bool mods = m_st.ctrl || m_st.altm || m_st.meta;
    if (!lang.ime.empty() && ComposePress(k)) return;
    if (!DirectVkActive() && !StartsWith(k.act, "sugg:")) {
        NoteWord(k);
        const bool keepAutoSpace = k.act == "shift" || k.act == "caps" || k.act == "p123" || k.act == "psym" ||
                                   k.act == "abc" || k.act == "alt" || k.act == "panel" || k.act == "curve" ||
                                   k.act == "swipe" || k.act == "ime";
        if (m_autoSpace && !keepAutoSpace) {
            m_autoSpace = false;
            const std::string c = (!mods && !m_st.fn && (k.np.empty() || m_st.numlock) && (k.ch || k.sym || k.ins)) ? CharFor(k) : "";
            if (c.size() == 1 && std::string(".,!?;:").find(c) != std::string::npos) {  // "word." not "word ."
                Tap(VK_BACK, false, false);
                TypeText(c + " ");
                m_afterLetter = false;
                if (m_st.shift) {
                    if (ShiftHeld()) m_shiftTyped = true;
                    else m_st.shift = false;
                }
                return;
            }
        }
    }
    if (!k.np.empty() && !m_st.numlock) {  // the numpad with Num Lock off: 7 Home, 8 up, ...
        if (const uint16_t vk = NumpadKey(k.np)) {
            m_afterLetter = false;
            Tap(vk, true, true);
            ModsUsed();
        }
        return;
    }
    if (m_st.fn && d.HasFn(k.act)) {  // Fn + key: Home / End / PgUp / PgDn / volume / media / Insert
        Tap(FnKey(k.act), true, true);
        ModsUsed();
        return;
    }
    if (m_st.fn && m_st.layout == "minimal") {
        const std::string* digitKey = k.ch ? &*k.ch : k.ins ? &*k.ins : k.sym ? &(*k.sym)[0] : nullptr;
        if (digitKey && digitKey->size() == 1) {
            if (const uint16_t fnVk = ResolveMinimalFnKey((*digitKey)[0])) {
                Tap(fnVk, true, true);
                ModsUsed();
                return;
            }
        }
    }
    if (k.ch || k.sym || k.ins) {
        const std::string c = CharFor(k);
        if (k.ch && m_st.alt >= 0) m_st.alt = -1;  // an accent was picked: back to plain letters
        if (lang.romaji && !mods) {
            if (k.ch && c.size() == 1 && c[0] >= 'a' && c[0] <= 'z') {
                TypeText(c);
                auto [n, kana] = RomajiFeed(c);
                if (n) ReplaceTyped(n, kana);
            } else {
                auto [n, kana] = RomajiFlush();
                if (n) ReplaceTyped(n, kana);
                TypeText(d.JaPunct(c));
            }
        } else if ((mods || DirectVkActive()) && c.size() == 1) {
            if (!TapCharVk(c, mods)) TypeText(c);
        } else {
            TypeText(c);
        }
        m_lastChar = Length(c) == 1 ? c : "";
        // a word or sentence just ended right here: a swiped word next gets a space first
        m_afterLetter = Length(c) == 1 && (d.IsAlpha(c) || d.IsDigit(c) || std::string(".,!?;:)").find(c) != std::string::npos);
        if (k.emoji && !c.empty()) {  // for the Recent tab
            auto& rec = m_conf.recent;
            rec.erase(std::remove(rec.begin(), rec.end(), c), rec.end());
            rec.insert(rec.begin(), c);
            if (rec.size() > 30) rec.resize(30);
            m_st.erecent = rec;  // the grid reads m_st, so without this the version bump below re-lays out an identical grid
            ++m_emojiListVersion;
            Save();
        }
    } else {
        const std::string& a = k.act;
        if (lang.romaji) {
            if (a == "back" && !mods) {
                if (!m_romajiBuf.empty()) m_romajiBuf.pop_back();
            } else if (a == "space" || a == "enter" || a == "tab") {
                auto [n, kana] = RomajiFlush();
                if (n) ReplaceTyped(n, kana);
            } else {
                m_romajiBuf.clear();
            }
        }
        if (const uint16_t vk = Named(a)) {
            m_afterLetter = false;
            Tap(vk, true, a != "space");
            if (m_st.shift && a != "space") {
                if (ShiftHeld()) m_shiftTyped = true;
                else m_st.shift = false;
            }
        } else if (a == "shift") {  // tap twice quickly for Caps Lock
            m_shiftTyped = false;
            if (m_st.caps) {
                m_st.caps = m_st.shift = false;
            } else if (m_now - m_lastShift < 0.35f && m_st.shift && m_prevAct == "shift") {
                m_st.caps = true;
                m_st.shift = false;
            } else {
                m_st.shift = !m_st.shift;
            }
            m_lastShift = m_now;
        } else if (a == "caps") {
            m_st.caps = !m_st.caps;
            m_st.shift = false;
        } else if (a == "ctrl") {
            m_st.ctrl = LockTap("ctrl", m_st.ctrl, m_now);
        } else if (a == "swipe") {
            m_st.swipe = !m_st.swipe;
            Save();
            if (!m_st.swipe) {
                m_swipeProbe = false;
            } else if (lang.kana || lang.romaji || !lang.ime.empty() || lang.flick) {
                Flash("Swipe typing isn't available for " + lang.name + " yet");
            } else if (DirectVkActive()) {
                Flash("Swipe typing is off while typing to the PC directly");
            } else {
                // no word-list parse here (this is the render thread): the warming worker checks
                // it and Size() flashes the answer when it arrives
                m_swipeProbe = true;
                WarmSwipe();
            }
        } else if (StartsWith(a, "sugg:")) {
            int idx = -1;
            if (ParseInt(a, 5, idx)) PickSuggestion(idx);
            return;
        } else if (a == "dakuten" || a == "small" || a == "flickmod") {  // change the kana just typed: か → が
            const std::string n = a == "dakuten" ? d.Dakuten(m_lastChar) : a == "small" ? d.Small(m_lastChar) : d.FlickMod(m_lastChar);
            if (!m_lastChar.empty() && !n.empty()) {
                ReplaceTyped(1, n);
                m_lastChar = n;
            }
        } else if (a == "fn") {
            m_st.fn = LockTap("fn", m_st.fn, m_now);
        } else if (a == "super") {
            m_st.meta = LockTap("super", m_st.meta, m_now);
        } else if (a == "start") {  // the Windows key
            Tap(VK_WIN, false, false);
        } else if (a == "numlock") {
            m_st.numlock = !m_st.numlock;
        } else if (a == "alt-mod") {
            m_st.altm = LockTap("alt-mod", m_st.altm, m_now);
        } else if (a == "alt") {  // the accent key: the next set of accented letters, then back to plain
            const int n = int(lang.layers.size());
            m_st.alt = m_st.alt + 1 < n ? m_st.alt + 1 : -1;
        } else if (StartsWith(a, "lang:")) {
            m_st.lang = a.substr(5);
            m_st.page = "abc";
            m_st.alt = -1;
            ClearComposition();
            Save();
        } else if (StartsWith(a, "lgroup:")) {
            m_st.lgroup = a.substr(7);
        } else if (a == "lback") {
            m_st.lgroup.clear();
        } else if (StartsWith(a, "lpage:")) {
            int delta = 0;
            if (ParseInt(a, 6, delta)) {
                const int perPage = std::max(1, Data::kLangCols * Data::kLangRows);
                const int maxPage = std::max(0, (int(d.Groups().size()) - 1) / perPage);
                m_st.lpage = std::clamp(m_st.lpage + delta, 0, maxPage);
            }
        } else if (StartsWith(a, "fmt:")) {
            m_st.fmt = a.substr(4);
            m_st.page = "abc";
            m_st.alt = -1;
            Save();
        } else if (a == "p123") {
            m_st.page = "123";
        } else if (a == "psym") {
            m_st.page = "sym";
        } else if (a == "abc") {
            m_st.page = "abc";
        } else if (a == "ime") {  // the PC's input method: the badge that shows its mode switches it
            RC_LOGI("Keyboard: asked the PC to switch its input method");
            if (m_out.imeToggle) m_out.imeToggle();
        } else if (a == "undo" || a == "cut" || a == "copy" || a == "paste" || a == "selall") {
            const uint16_t letter = a == "undo" ? 'Z' : a == "cut" ? 'X' : a == "copy" ? 'C' : a == "paste" ? 'V' : 'A';
            // Shortcut names only: what the wearer types is never written to the log.
            RC_LOGI("Keyboard: shortcut Ctrl+%c sent to the PC", int(letter));
            Combo({VK_CTRL, letter});
        } else if (uint16_t combo[3]{}; const int comboLen = ResolveShortcutCombo(a, combo)) {
            if (comboLen == 2) Combo({combo[0], combo[1]});
            else if (comboLen == 3) Combo({combo[0], combo[1], combo[2]});
            RC_LOGI("Keyboard: shortcut %s sent to the PC (%d keys)", a.c_str(), comboLen);
            if (a == "ctrl-alt-del") Flash("Ctrl+Alt+Del", 1.2f);
        } else if (a == "etone") {  // skin tone: none, then light to dark
            m_st.etone = m_st.etone < 4 ? m_st.etone + 1 : -1;
            Save();
        } else if (a == "emoji" && m_st.page == "emoji") {  // the emoji button again: back to the letters
            m_st.page = "abc";
        } else if (a == "emoji") {
            m_st.page = "emoji";
            m_st.epage = 0;
            m_st.erecent = m_conf.recent;
            m_st.efav = m_conf.fav;
            // Recent first once it has a row's worth, then Favorites if you have any, otherwise the faces
            m_st.ecat = int(m_st.erecent.size()) >= (m_st.layout == "minimal" ? 10 : 14) ? 0 : !m_st.efav.empty() ? Data::kFavTab : 1;
        } else if (StartsWith(a, "ecat:")) {
            int cat = 0;
            if (ParseInt(a, 5, cat)) {
                m_st.ecat = cat;
                m_st.epage = 0;
                m_st.erecent = m_conf.recent;
                m_st.efav = m_conf.fav;
            }
        } else if (StartsWith(a, "epage:")) {
            int delta = 0;
            if (ParseInt(a, 6, delta)) {
                const int maxPage = std::max(0, d.EmojiPages() - 1);
                m_st.epage = std::clamp(m_st.epage + delta, 0, maxPage);
            }
        } else if (a == "curve") {
            m_st.curved = !m_st.curved;
            Save();
        } else if (a == "panel") {
            m_st.panel = !m_st.panel;
            Save();
        } else if (StartsWith(a, "lay-")) {
            m_st.layout = a.substr(4);
            m_st.page = "abc";
            Save();
        } else if (a == "bar-more") {  // the bar's drawer: the editing shortcuts and the toggles
            m_st.barMore = !m_st.barMore;
        } else if (a == "recenter") {
            if (m_out.recenter) m_out.recenter();
        } else if (a == "hide") {
            if (m_out.hide) m_out.hide();
        }
    }
    if ((k.ch || k.sym || k.ins) && m_st.shift) {
        if (ShiftHeld()) m_shiftTyped = true;  // Shift held down with the other hand: on until it's let go
        else m_st.shift = false;
    }
    if (m_st.fn && k.act != "fn" && k.act != "ctrl" && k.act != "alt-mod" && k.act != "super" && k.act != "shift" && k.act != "caps" &&
        !m_st.locks.count("fn"))
        m_st.fn = false;  // Fn is for one key
    if ((m_st.ctrl || m_st.altm || m_st.meta) && k.act != "ctrl" && k.act != "alt-mod" && k.act != "super" && k.act != "shift" &&
        k.act != "caps" && k.act != "fn") {
        // Ctrl / Alt / Super apply to the next key, then switch off (unless locked on with a double tap)
        if (!m_st.locks.count("ctrl")) m_st.ctrl = false;
        if (!m_st.locks.count("alt-mod")) m_st.altm = false;
        if (!m_st.locks.count("super")) m_st.meta = false;
    }
}

// ---------------------------------------------------------------------------------------
// Japanese typed in English letters (languages.Romaji)
// ---------------------------------------------------------------------------------------

std::pair<size_t, std::string> Keyboard::RomajiFeed(const std::string& c) {
    if (c.empty()) return {0, ""};
    const auto& kana = Data::Get().Romaji();
    static std::set<std::string> prefixes;
    if (prefixes.empty()) {
        for (const auto& [k, v] : kana)
            for (size_t i = 1; i <= k.size(); i++) prefixes.insert(k.substr(0, i));
        prefixes.insert("tc");
    }
    m_romajiBuf += char(tolower(static_cast<unsigned char>(c[0])));
    const size_t onScreen = m_romajiBuf.size();
    std::string out;
    while (!m_romajiBuf.empty()) {
        const std::string b = m_romajiBuf;
        bool longer = false;
        for (const auto& [k, v] : kana) longer = longer || (k != b && k.rfind(b, 0) == 0);
        const auto vowel = [](char x) { return std::string("aiueo").find(x) != std::string::npos; };
        if (kana.count(b) && !longer) {
            out += kana.at(b);
            m_romajiBuf.clear();
        } else if ((b.size() >= 2 && b[0] == b[1] && std::string("aiueon").find(b[0]) == std::string::npos &&
                    std::isalpha(static_cast<unsigned char>(b[0]))) ||
                   b.rfind("tch", 0) == 0) {
            out += "っ";  // double consonant: small tsu
            m_romajiBuf = b.substr(1);
        } else if (b.rfind("nn", 0) == 0) {  // nn: ん (a lone nn waits)
            if (b.size() == 2) break;
            if (b[2] == '\'') {
                out += "ん";
                m_romajiBuf = b.substr(3);
                continue;
            }
            const bool v = vowel(b[2]) || b[2] == 'y';
            out += "ん";
            m_romajiBuf = v ? b.substr(1) : b.substr(2);
        } else if (b[0] == 'n' && b.size() >= 2 && !vowel(b[1]) && b[1] != 'y' && b[1] != '\'') {  // n + consonant: ん
            out += "ん";
            m_romajiBuf = b.substr(1);
        } else if (prefixes.count(b)) {
            if (kana.count(b) && b.size() == 1) {  // a lone vowel never starts anything longer
                out += kana.at(b);
                m_romajiBuf.clear();
            }
            break;  // wait for more letters
        } else {  // no kana starts like this: the first letter stays as typed
            out += b[0];
            m_romajiBuf = b.substr(1);
        }
    }
    if (out.empty()) return {0, ""};
    return {onScreen, out + m_romajiBuf};
}

std::pair<size_t, std::string> Keyboard::RomajiFlush() {
    if (m_romajiBuf == "n" || m_romajiBuf == "nn") {
        const size_t n = m_romajiBuf.size();
        m_romajiBuf.clear();
        return {n, "ん"};
    }
    m_romajiBuf.clear();
    return {0, ""};
}

// ---------------------------------------------------------------------------------------
// Korean and Vietnamese: composed as you type (ime.hangul / ime.telex). BetterFrame shows the
// word being composed in its word bar until it's done; here it's in the app typed into, kept
// up to date by replacing it.
// ---------------------------------------------------------------------------------------

std::string Keyboard::Compose() const {
    const Data& d = Data::Get();
    const Lang& lang = d.Language(m_st.lang);
    if (lang.ime == "ko") {
        const auto& t = d.HangulTables();
        auto index = [](const std::vector<std::string>& v, const std::string& c) {
            auto it = std::find(v.begin(), v.end(), c);
            return it == v.end() ? -1 : int(it - v.begin());
        };
        std::string out, cho, jung, jong;
        auto flush = [&] {
            const int ci = index(t.cho, cho), ji = index(t.jung, jung), ki = index(t.jong, jong);
            if (!cho.empty() && !jung.empty() && ci >= 0 && ci < 19 && ji >= 0 && ji < 21 && ki >= 0 && ki < 28) {
                const uint32_t cp = 0xAC00u + uint32_t((ci * 21 + ji) * 28 + ki);
                out += {char(0xE0 | (cp >> 12)), char(0x80 | ((cp >> 6) & 0x3F)), char(0x80 | (cp & 0x3F))};
            } else {
                out += cho + jung + jong;
            }
            cho.clear();
            jung.clear();
            jong.clear();
        };
        std::map<std::string, std::pair<std::string, std::string>> split;
        for (const auto& [ab, v] : t.cc) {
            const auto cs = Chars(ab);
            if (cs.size() >= 2) split[v] = {cs[0], cs[1]};
        }
        for (const std::string& c : m_units) {
            if (index(t.jung, c) >= 0) {  // a vowel
                if (!jong.empty()) {  // the last consonant moves on to start the new syllable
                    std::string keep, move = jong;
                    if (auto s = split.find(jong); s != split.end()) {
                        keep = s->second.first;
                        move = s->second.second;
                    }
                    jong = keep;
                    flush();
                    cho = move;
                    jung = c;
                } else if (!jung.empty() && t.vv.count(jung + c)) {
                    jung = t.vv.at(jung + c);
                } else if (!cho.empty() && jung.empty()) {
                    jung = c;
                } else {
                    flush();
                    jung = c;
                }
            } else if (index(t.cho, c) >= 0 || index(t.jong, c) >= 0) {  // a consonant
                if (!cho.empty() && !jung.empty() && jong.empty() && index(t.jong, c) >= 0) {
                    jong = c;
                } else if (!cho.empty() && !jung.empty() && !jong.empty() && t.cc.count(jong + c)) {
                    jong = t.cc.at(jong + c);
                } else {
                    if (!cho.empty() || !jung.empty() || !jong.empty()) flush();
                    cho = c;
                }
            } else {
                if (!cho.empty() || !jung.empty() || !jong.empty()) flush();
                out += c;
            }
        }
        if (!cho.empty() || !jung.empty() || !jong.empty()) flush();
        return out;
    }
    // Vietnamese, the Telex way: aa â, aw ă, ee ê, oo ô, ow ơ, uw ư, dd đ; s f r x j the tones
    const std::vector<std::string> vowels = Chars(d.ViVowels());
    const auto isVowel = [&](const std::string& c) { return std::find(vowels.begin(), vowels.end(), d.LowerWord(c)) != vowels.end(); };
    const Lang& en = d.Language("en-US");
    std::vector<std::string> out;
    std::string tone;
    for (const std::string& k : m_units) {
        const std::string lk = d.LowerWord(k);
        const bool up = k != lk;
        const std::string prev = out.empty() ? "" : out.back(), lp = d.LowerWord(prev);
        const bool prevUp = !prev.empty() && prev != lp;
        if (std::string("sfrxj").find(lk) != std::string::npos && lk.size() == 1 && std::any_of(out.begin(), out.end(), isVowel)) {
            if (tone == lk) {  // twice: the letter itself, no tone
                tone.clear();
                out.push_back(k);
            } else {
                tone = lk;
            }
            continue;
        }
        if (lk == "z" && !tone.empty()) {
            tone.clear();
            continue;
        }
        if (lk == "d" && lp == "d") {
            out.back() = prevUp ? "Đ" : "đ";
            continue;
        }
        if ((lk == "a" || lk == "e" || lk == "o") && lp == lk) {
            const std::string r = lk == "a" ? "â" : lk == "e" ? "ê" : "ô";
            out.back() = prevUp ? d.Upper(r, en) : r;
            continue;
        }
        if (lk == "w") {  // uo + w: ươ; a: ă; o: ơ; u: ư; nothing to change: ư
            std::vector<std::string> low;
            for (const auto& c : out) low.push_back(d.LowerWord(c));
            int j = -1, i = -1;
            for (int p = int(low.size()) - 1; p >= 0 && j < 0; p--)
                if (low[p] == "a" || low[p] == "o" || low[p] == "u") j = p;
            for (int p = int(low.size()) - 2; p >= 0 && i < 0; p--)
                if (low[p] == "u" && low[p + 1] == "o") i = p;
            auto noVowelAfter = [&](int from) {
                for (size_t p = size_t(from); p < low.size(); p++)
                    if (isVowel(low[p])) return false;
                return true;
            };
            if (i >= 0 && noVowelAfter(i + 2)) {
                out[i] = out[i] != low[i] ? "Ư" : "ư";
                out[i + 1] = out[i + 1] != low[i + 1] ? "Ơ" : "ơ";
                continue;
            }
            if (j >= 0 && noVowelAfter(j + 1)) {
                const std::string r = low[j] == "a" ? "ă" : low[j] == "o" ? "ơ" : "ư";
                out[j] = out[j] != low[j] ? d.Upper(r, en) : r;
                continue;
            }
            out.push_back(up ? "Ư" : "ư");
            continue;
        }
        out.push_back(k);
    }
    if (!tone.empty()) {  // the tone mark on the right vowel (the modern rule)
        std::vector<std::string> low;
        for (const auto& c : out) low.push_back(d.LowerWord(c));
        int start = -1;
        for (size_t p = 0; p < low.size() && start < 0; p++)
            if (isVowel(low[p])) start = int(p);
        if (start >= 0) {
            int end = start;
            while (end + 1 < int(low.size()) && isVowel(low[end + 1])) end++;
            if (((low[start] == "u" && start > 0 && low[start - 1] == "q") || (low[start] == "i" && start > 0 && low[start - 1] == "g")) &&
                end > start)
                start++;
            auto isSpecialVowel = [](const std::string& s) {
                return s == "ă" || s == "â" || s == "ê" || s == "ô" || s == "ơ" || s == "ư";
            };
            int at = -1;
            for (int p = start; p <= end; p++)
                if (isSpecialVowel(low[p])) at = p;
            if (at < 0) {
                std::string cl;
                for (int p = start; p <= end; p++) cl += low[p];
                if (start == end) at = start;
                else if (end + 1 < int(low.size())) at = end;
                else if (end - start == 1) at = (cl == "oa" || cl == "oe" || cl == "uy") ? start + 1 : start;
                else at = start + 1;
            }
            if (at >= 0 && at < int(out.size())) {
                const std::string t = d.ViTone(out[at], tone);
                if (!t.empty()) out[at] = t;
            }
        }
    }
    std::string word;
    for (const auto& c : out) word += c;
    return word;
}

bool Keyboard::ComposePress(const Key& k) {
    const Lang& lang = Data::Get().Language(m_st.lang);
    if (lang.ime != "ko" && lang.ime != "vi") return false;
    const bool mods = m_st.ctrl || m_st.altm || m_st.meta || m_st.fn;
    auto update = [&] {
        const std::string now = Compose();
        ReplaceTyped(Length(m_composed), now);
        m_composed = now;
    };
    if (k.ch && !mods && (lang.ime == "ko" || Data::Get().IsAlpha(CharFor(k)))) {
        m_units.push_back(CharFor(k));
        update();
        if (m_st.shift) {
            if (ShiftHeld()) m_shiftTyped = true;
            else m_st.shift = false;
        }
        return true;
    }
    if (k.act == "back" && !mods && !m_units.empty()) {
        m_units.pop_back();
        update();
        if (m_units.empty()) m_composed.clear();
        return true;
    }
    if (k.act != "shift" && k.act != "caps") {  // anything else ends the word
        m_units.clear();
        m_composed.clear();
    }
    return false;
}

// ---------------------------------------------------------------------------------------
// Swipe typing and the word bar
// ---------------------------------------------------------------------------------------

std::string Keyboard::SwipeLang() const {
    const Lang& lang = Data::Get().Language(m_st.lang);
    if (lang.kana || lang.romaji || !lang.ime.empty() || lang.flick) return "";
    const std::string code = lang.code.substr(0, lang.code.find('-'));
    if (!m_decoder) return "";
    // The warming worker parses the word list and builds the index: never do that here (this
    // runs on the render thread). Answer from its last result, the language being warmed right
    // now, or what was checked last.
    {
        std::lock_guard<std::mutex> wl(m_warmLock);
        if (m_warmDoneCode == code) return m_warmDoneOk ? code : "";
        if (m_warmActive == code || (m_warmWanted && m_warmPendingCode == code)) return code;
    }
    std::unique_lock<std::recursive_mutex> l(m_decoder->Lock(), std::try_to_lock);
    if (!l.owns_lock()) {
        if (m_swipeCodeOk && m_swipeCode == code) return code;
        return "";
    }
    const bool ok = m_decoder->Available(code);
    m_swipeCode = code;
    m_swipeCodeOk = ok;
    return ok ? code : "";
}

bool Keyboard::SwipeReady(const Key& k) const {
    return !DirectVkActive() && m_st.swipe && k.ch && m_st.page == "abc" && m_st.alt < 0 &&
           !(m_st.ctrl || m_st.altm || m_st.meta || m_st.fn) && !SwipeLang().empty();
}

float Keyboard::KeyW() const {
    float s = 0;
    int n = 0;
    for (const Item& it : m_items)
        if (it.k.ch) {
            s += it.W();
            n++;
        }
    return n ? s / n : 60;
}

bool Keyboard::RealSwipe(Swipe& sw) const {
    if (sw.real) return true;
    float length = 0;
    for (size_t i = 1; i < sw.pts.size(); i++) length += std::hypot(sw.pts[i].x - sw.pts[i - 1].x, sw.pts[i].y - sw.pts[i - 1].y);
    if (kb::IsSwipeTrajectory(sw.keys.size(), length, KeyW())) sw.real = true;
    return sw.real;
}

bool Keyboard::DrawSwipe(Swipe& sw) const {
    if (RealSwipe(sw)) return true;
    if (sw.keys.size() < 2) return false;
    float length = 0;
    for (size_t i = 1; i < sw.pts.size(); i++) length += std::hypot(sw.pts[i].x - sw.pts[i - 1].x, sw.pts[i].y - sw.pts[i - 1].y);
    return length >= KeyW() * 0.8f;
}

bool Keyboard::HeldStill(const Swipe& sw, int item) const {
    if (item < 0 || item >= int(m_items.size())) return false;
    const Item& it = m_items[item];
    const float pad = it.W() * 0.15f;
    for (size_t i = sw.pts.size() > 12 ? sw.pts.size() - 12 : 0; i < sw.pts.size(); i++) {
        const Pt& p = sw.pts[i];
        if (p.x < it.x0 - pad || p.x > it.x1 + pad || p.y < it.y0 - pad || p.y > it.y1 + pad) return false;
    }
    return sw.keys.size() < 2;
}

std::map<std::string, Pt> Keyboard::SwipeKeys(float* kw) const {
    std::map<std::string, Pt> keys;
    float s = 0;
    int n = 0;
    for (const Item& it : m_items)
        if (it.k.ch) {
            keys[*it.k.ch] = {(it.x0 + it.x1) / 2, (it.y0 + it.y1) / 2};
            s += it.W();
            n++;
        }
    if (kw) *kw = n ? s / n : 60;
    return keys;
}

void Keyboard::WarmSwipe() {
    // Warming parses the whole word list into a resident index (~10 MB for en): that runs on a
    // worker thread, never on the render thread. A newer request replaces one still waiting;
    // the index remembers which language and keys it was built for. Swipe off: nothing to do.
    if (!m_decoder || !m_st.swipe) return;
    const Lang& lang = Data::Get().Language(m_st.lang);
    if (lang.kana || lang.romaji || !lang.ime.empty() || lang.flick) return;
    const std::string code = lang.code.substr(0, lang.code.find('-'));
    // Off the letters page the swipe button still asks whether this language has a word list:
    // an empty key map warms just that answer (Decoder::Warm skips the index build for it)
    auto keys = m_st.page == "abc" ? SwipeKeys(nullptr) : std::map<std::string, Pt>{};
    if (keys.empty() && !m_swipeProbe) return;
    {
        std::lock_guard<std::mutex> l(m_warmLock);
        m_warmPendingCode = code;
        m_warmPendingKeys = std::move(keys);
        m_warmWanted = true;
    }
    if (!m_warmThread.joinable()) m_warmThread = std::thread([this] { WarmLoop(); });
    m_warmCv.notify_one();
}

void Keyboard::WarmLoop() {
    for (;;) {
        std::string code;
        std::map<std::string, Pt> keys;
        {
            std::unique_lock<std::mutex> l(m_warmLock);
            m_warmCv.wait(l, [this] { return m_warmStop || m_warmWanted; });
            if (m_warmStop) return;
            code = std::move(m_warmPendingCode);
            keys = std::move(m_warmPendingKeys);
            m_warmPendingCode.clear();
            m_warmPendingKeys.clear();
            m_warmWanted = false;
            m_warmActive = code;
        }
        if (!code.empty() && m_decoder) {
            m_decoder->Warm(code, keys);
            bool ok = false;
            {
                std::lock_guard<std::recursive_mutex> dl(m_decoder->Lock());
                ok = m_decoder->Available(code);  // (cached by now: no parse)
            }
            {
                std::lock_guard<std::mutex> l(m_warmLock);
                m_warmDoneCode = code;
                m_warmDoneOk = ok;
            }
            if (code != "en") {  // English is the fallback for the languages without a list of their own
                bool more = false;
                {
                    std::lock_guard<std::mutex> l(m_warmLock);
                    more = m_warmWanted || m_warmStop;
                }
                if (!more) m_decoder->Warm("en", {});
            }
        }
        {
            std::lock_guard<std::mutex> l(m_warmLock);
            if (m_warmActive == code) m_warmActive.clear();
        }
    }
}

void Keyboard::FinishSwipe(int sl, float now) {
    if (sl < 0 || sl >= 2) return;
    std::unique_ptr<Swipe> sw = std::move(m_slots[sl].swipe);
    if (g_kbCache.owner == this) g_kbCache.previewN[sl] = 0;
    if (!sw || sw->held) return;  // (a held, repeating letter: already typed)
    float kw = 60;
    const auto keys = SwipeKeys(&kw);
    float length = 0;
    for (size_t i = 1; i < sw->pts.size(); i++) length += std::hypot(sw->pts[i].x - sw->pts[i - 1].x, sw->pts[i].y - sw->pts[i - 1].y);
    const bool hasStart = sw->start >= 0 && sw->start < int(m_items.size());
    const Key start = hasStart ? m_items[sw->start].k : Key{};
    // a tap where the ray drifted a little is still a tap: only a real sweep counts as a swipe
    if (!kb::IsSwipeTrajectory(sw->keys.size(), length, kw)) {
        if (hasStart) {
            m_slots[sl].pressedUntil = now + 0.11f;
            Press(start, true);  // (its click already played when it was pressed)
        }
        return;
    }
    const Data& d = Data::Get();
    const Lang& lang = d.Language(m_st.lang);
    const bool langSupportsSwipe = !lang.kana && !lang.romaji && lang.ime.empty() && !lang.flick;
    const std::string code = langSupportsSwipe ? lang.code.substr(0, lang.code.find('-')) : "";
    if (!m_decoder || code.empty()) {
        if (hasStart) Press(start, true);
        return;
    }
    bool avail = false;
    std::vector<std::string> words;
    {
        std::lock_guard<std::recursive_mutex> l(m_decoder->Lock());
        avail = m_decoder->Available(code);
        if (avail) words = m_decoder->Decode(code, sw->pts, keys, kw);
    }
    if (!avail) {
        if (hasStart) Press(start, true);
        return;
    }
    m_previewWord.clear();
    if (words.empty()) {
        Flash("Didn't catch that word");
        Sound(false);
        return;
    }
    for (std::string& w : words) {  // Shift / Caps Lock apply to swiped words too
        if (sw->caps) {
            w = d.UpperWord(w, lang);
        } else if (sw->shift) {
            kb::UppercaseFirstCharSafe(w, [&](const std::string& s) { return Chars(s); },
                                       [&](const std::string& c) { return d.Upper(c, lang); });
        }
    }
    // a word typed by tapping just before: a space between it and the swiped one
    TypeText(std::string(sw->after ? " " : "") + words[0] + " ");
    m_afterLetter = false;
    m_lastSwipe = words[0] + " ";
    m_autoSpace = true;
    if (m_st.shift) {
        if (ShiftHeld()) m_shiftTyped = true;
        else m_st.shift = false;
    }
    // with the word bar on, the next best guesses wait there in case it picked the wrong one
    m_wordList.assign(words.begin(), words.begin() + std::min<size_t>(3, words.size()));
    m_wordMode = "swipe";
    m_wordSel = 0;
    m_curWord.clear();
    m_lastPress = now;
}

void Keyboard::PickSuggestion(int i) {
    if (!m_st.words || DirectVkActive() || i < 0 || i >= int(m_wordList.size())) return;
    Sound(false);
    const std::string w = m_wordList[i];
    if (m_wordMode == "swipe") {  // swap the swiped word for this one
        if (m_lastSwipe.empty() || i == m_wordSel) return;
        ReplaceTyped(Length(m_lastSwipe), w + " ");
        m_lastSwipe = w + " ";
        m_wordSel = i;
        m_autoSpace = true;
        m_afterLetter = false;
    } else {  // finish the word being typed with this one
        ReplaceTyped(Length(m_curWord), w + " ");
        m_lastSwipe = w + " ";
        m_autoSpace = true;
        m_afterLetter = false;
        m_wordList.clear();
        m_curWord.clear();
    }
    if (m_st.shift && !m_st.caps) m_st.shift = false;
}

void Keyboard::NoteWord(const Key& k, const std::string& typed) {
    if (!m_st.words || DirectVkActive()) return;
    const Data& d = Data::Get();
    const std::string c = k.ch ? (typed.empty() ? CharFor(k) : typed) : "";
    if (Length(c) == 1 && (d.IsAlpha(c) || c == "'") && !(m_st.ctrl || m_st.altm || m_st.meta)) {
        m_curWord += c;
    } else if (k.act == "back") {
        auto cs = Chars(m_curWord);
        if (!cs.empty()) cs.pop_back();
        m_curWord.clear();
        for (auto& x : cs) m_curWord += x;
    } else if (k.act == "shift" || k.act == "caps" || k.act == "panel" || k.act == "curve" || k.act == "swipe") {
        return;  // (doesn't end the word)
    } else {
        m_curWord.clear();
    }
    m_wordMode = "type";
    m_wordSel = -1;
    m_wordsDue = true;
}

void Keyboard::NoteWordReplaceLast(const std::string& c) {
    // a held key turned the character just typed into another (a → A, , → <): the word
    // being typed ends with the one that's really there now
    if (!m_st.words || DirectVkActive() || m_curWord.empty() || Length(c) != 1) return;
    const Data& d = Data::Get();
    if (!(d.IsAlpha(c) || c == "'")) return;
    auto cs = Chars(m_curWord);
    if (cs.empty()) return;
    cs.back() = c;
    m_curWord.clear();
    for (const auto& x : cs) m_curWord += x;
    m_wordMode = "type";
    m_wordSel = -1;
    m_wordsDue = true;
}

void Keyboard::UpdateWords(float now) {
    if (!m_st.words || DirectVkActive() || !m_decoder) return;
    Swipe* sw = nullptr;
    int swSlot = -1;
    for (int sl = 0; sl < 2; sl++) {
        Swipe* cand = m_slots[sl].swipe.get();
        if (cand && !cand->held && cand->pts.size() > 1 && RealSwipe(*cand)) {
            sw = cand;
            swSlot = sl;
        }
    }
    if (sw && swSlot >= 0) {  // the word the swipe is spelling, as it goes
        const size_t lastPreviewN = g_kbCache.owner == this ? g_kbCache.previewN[swSlot] : 0;
        if ((now < m_previewT || now - m_previewT > 0.12f) && sw->pts.size() != lastPreviewN) {
            const Data& d = Data::Get();
            const Lang& lang = d.Language(m_st.lang);
            if (!lang.kana && !lang.romaji && lang.ime.empty() && !lang.flick) {
                const std::string code = lang.code.substr(0, lang.code.find('-'));
                float kw = 60.f;
                const auto keys = SwipeKeys(&kw);
                std::unique_lock<std::recursive_mutex> tryLock(m_decoder->Lock(), std::try_to_lock);
                if (tryLock.owns_lock()) {
                    const bool avail = m_decoder->Available(code);
                    if (avail) {
                        m_previewT = now;
                        if (g_kbCache.owner == this) g_kbCache.previewN[swSlot] = sw->pts.size();
                        const std::vector<std::string> ws = m_decoder->Decode(code, sw->pts, keys, kw, 1);
                        tryLock.unlock();
                        std::string w = ws.empty() ? "" : ws[0];
                        if (!w.empty() && sw->caps) w = d.UpperWord(w, lang);
                        else if (!w.empty() && sw->shift) {
                            kb::UppercaseFirstCharSafe(w, [&](const std::string& s) { return Chars(s); },
                                                       [&](const std::string& c) { return d.Upper(c, lang); });
                        }
                        m_previewWord = w;
                    }
                }
            }
        }
    } else {
        m_previewWord.clear();
        if (g_kbCache.owner == this) g_kbCache.previewN[0] = g_kbCache.previewN[1] = 0;
    }
    if (m_wordsDue && m_wordMode == "type") {
        if (m_curWord.empty()) {
            m_wordsDue = false;
            m_wordList.clear();
            return;
        }
        const Data& d = Data::Get();
        const Lang& lang = d.Language(m_st.lang);
        if (lang.kana || lang.romaji || !lang.ime.empty() || lang.flick) {
            m_wordsDue = false;
            m_wordList = {m_curWord};
            return;
        }
        const std::string code = lang.code.substr(0, lang.code.find('-'));
        const std::string low = d.LowerWord(m_curWord);
        const bool allUpper = Length(m_curWord) > 1 && d.UpperWord(m_curWord, lang) == m_curWord && low != m_curWord;
        const auto curCs = Chars(m_curWord);
        const std::string first = curCs.empty() ? std::string{} : curCs[0];
        const bool firstUpper = !first.empty() && d.LowerWord(first) != first;
        std::vector<std::string> rawComps;
        {
            std::unique_lock<std::recursive_mutex> tryLock(m_decoder->Lock(), std::try_to_lock);
            if (!tryLock.owns_lock()) return;  // retry next frame instead of stalling the VR render thread
            m_wordsDue = false;
            // Ask for a few extra: case conversion below can collapse two dictionary entries
            // ("US"/"us" under all-caps) into one, and the list shows at most two.
            if (m_decoder->Available(code)) rawComps = m_decoder->Completions(code, low, 4);
        }
        std::vector<std::string> comps;
        for (std::string w : rawComps) {
            if (allUpper) {
                w = d.UpperWord(w, lang);
            } else if (firstUpper) {
                kb::UppercaseFirstCharSafe(w, [&](const std::string& s) { return Chars(s); },
                                           [&](const std::string& c) { return d.Upper(c, lang); });
            }
            if (w != m_curWord && std::find(comps.begin(), comps.end(), w) == comps.end()) comps.push_back(w);
        }
        if (comps.size() > 2) comps.resize(2);
        m_wordList.clear();
        m_wordList.push_back(m_curWord);
        m_wordList.insert(m_wordList.end(), comps.begin(), comps.end());
    }
}

void Keyboard::FinishFlick(int sl) {
    if (sl < 0 || sl >= 2) return;
    Slot& s = m_slots[sl];
    const int item = s.flick;
    s.flick = -1;
    if (item < 0 || item >= int(m_items.size())) return;
    const auto& chars = m_items[item].k.flick;
    if (chars.empty()) return;
    Key k;
    k.ch = (s.flickDir >= 0 && s.flickDir < int(chars.size())) ? chars[s.flickDir] : chars[0];
    k.label = *k.ch;
    Press(k, true);
}

}  // namespace rv::kb

