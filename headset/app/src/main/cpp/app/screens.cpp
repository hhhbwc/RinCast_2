// The headset's windows: the main panel (computers, games, settings), keyboard,
// statistics, notices, the VR launch panel and the in-VR overlay.
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

#include "../gfx/sky.h"
#include "../xr/thumbstick_deadzone.h"
#include "media/music_tracks.h"
#include "../platform/jni_bridge.h"
#ifdef __ANDROID__
#endif
#include "app.h"
#include "rc/platform.h"
#include "rc/project.h"
#include "rc/settings_bounds.h"
#include "strings.h"

namespace rv::screens {

using namespace theme;

namespace {

App* g_app = nullptr;

#ifndef RINCAST_BUILD_ID
#define RINCAST_BUILD_ID "dev"
#endif
constexpr const char* kVersion = RINCAST_VERSION_STRING;

std::string JsonString(const json& j, const char* key, const std::string& def = {}) {
    if (!j.is_object()) return def;
    const auto it = j.find(key);
    return (it != j.end() && it->is_string()) ? it->get<std::string>() : def;
}

int JsonInt(const json& j, const char* key, int def = 0) {
    if (!j.is_object()) return def;
    const auto it = j.find(key);
    return (it != j.end() && it->is_number_integer()) ? it->get<int>() : def;
}

bool JsonBool(const json& j, const char* key, bool def = false) {
    if (!j.is_object()) return def;
    const auto it = j.find(key);
    return (it != j.end() && it->is_boolean()) ? it->get<bool>() : def;
}

// ---- shared drawing helpers -------------------------------------------------

bool IsLightTheme() { return kPanel.r > 0.5f; }

void CardShadow(Ui& ui, const Rect& r, float radius = kCardRadius, float blur = 14.f) {
    if (!IsLightTheme() || r.w <= 1.f || r.h <= 1.f) return;
    // Slight horizontal inset gives an overhead-lit shadow that fades cleanly inside scroll clips.
    ui.R().Shadow({r.x + 2.f, r.y + 3.f, std::max(1.f, r.w - 4.f), r.h}, radius, blur, Color::Hex(0x132030, 0.06f));
}

// Expands a scrollable page viewport by 8 px on each side so CardShadow does not hard-clip at the edges.
Rect ScrollViewport(const Rect& r) { return {r.x - 8.f, r.y, r.w + 16.f, r.h}; }

void Background(Ui& ui, const Rect& r) {
    // A soft top-to-bottom slate wash instead of flat black, with a hairline frame.
    ui.R().Gradient(r.Inset(1), kPanelTop, kPanel, kPanelRadius - 1.f);
    ui.R().RectBorder(r.Inset(1), Color(0, 0, 0, 0), kPanelRadius, kPanelBorder, 1.5f);
}

// Brand mark: ring, core and the broadcast arc.
void Logo(Ui& ui, float cx, float cy, float s) {
    UiRenderer& R = ui.R();
    R.Arc(cx, cy, s * 0.30f, s * 0.085f, 0.f, 6.2832f, kAccent);
    R.Circle(cx, cy, s * 0.095f, kAccent);
    R.Arc(cx, cy, s * 0.43f, s * 0.07f, -1.35f, 1.13f, kAccent);
}

std::string FormatMs(double v) {
    if (!std::isfinite(v)) return "–";
    char b[32];
    snprintf(b, sizeof(b), v >= 10 ? "%.0f" : "%.1f", v);
    return b;
}

std::string Percent(float v) {
    if (!std::isfinite(v)) return "0%";
    return std::to_string(int(std::round(v * 100.f))) + "%";
}

std::string PixelSize(int w, int h) { return std::to_string(w) + " × " + std::to_string(h); }

// Height of wrapped text, without drawing it.
float WrapHeight(Ui& ui, const std::string& text, float w, float size, float lineHeight) {
    return ui.R().WrapText(text, {0, 0, w, 0}, size, Color(0, 0, 0, 0), Face::Medium, lineHeight);
}

bool WrappedFitsHeight(size_t lineCount, float maxHeight, float lineHeight) {
    if (maxHeight <= 0.f || lineHeight <= 0.f) return true;
    const int maxLines = std::max(1, static_cast<int>(std::floor((maxHeight + 0.5f) / lineHeight)));
    return static_cast<int>(lineCount) <= maxLines;
}

// A button as wide as its label needs.
float ButtonWidth(Ui& ui, const std::string& label) { return std::max(150.f, ui.R().Measure(label, 21, Face::SemiBold) + 56); }

// Lays out buttons from the left, on one line. With maxRight set, a button never reaches
// past that x: its width is clamped to the room left.
struct ButtonRow {
    float x, y;
    float maxRight = 0.f;
    Rect last{};  // where the last button landed, e.g. for its countdown bar
    bool Add(Ui& ui, const char* id, const std::string& label, ButtonStyle style = ButtonStyle::Secondary, bool enabled = true, const char* icon = nullptr) {
        float w = ButtonWidth(ui, label) + (icon ? 36.f : 0.f);
        if (maxRight > 0.f) w = std::min(w, std::max(80.f, maxRight - x));
        last = {x, y, w, 54};
        const bool clicked = ui.Button(id, last, label, icon, style, enabled);
        x += w + 10;
        return clicked;
    }
};

// A column of settings, laid out from the top down. bottom remembers the lowest pixel drawn
// so far, so a card around a column can end just below its last control.
struct Column {
    float x, y, w;
    bool started = false;
    float bottom = 0.f;
};

// Starts a group of settings.
void Section(Ui& ui, Column& c, const std::string& text) {
    if (c.started) c.y += 24;
    c.started = true;
    ui.R().RectFill({c.x, c.y + 4, 4, 22}, kAccent, 2);
    ui.R().Text(text, c.x + 14, c.y, 28, kText, Face::SemiBold);
    c.bottom = std::max(c.bottom, c.y + 38.f);
    c.y += 46;
}

// Names the control under it.
void Label(Ui& ui, Column& c, const std::string& text, bool enabled = true) {
    ui.R().Text(text, c.x, c.y, 21, enabled ? kMuted : kFaint, Face::Medium);
    c.bottom = std::max(c.bottom, c.y + 27.f);
    c.y += 30;
}

// hint only where the name can't say it: a cost, or something it turns off.
bool CheckRow(Ui& ui, Column& c, const char* id, const std::string& label, bool& value, const std::string& hint = {}, bool enabled = true) {
    // The switch takes the last 64 px of the row; the hint sits under the label, lined up with it.
    const float textW = std::max(60.f, c.w - 80.f);
    const std::vector<std::string> hintLines = hint.empty() ? std::vector<std::string>{} : ui.R().WrapLines(hint, textW, 20, Face::Medium, 26);
    const float hintH = hintLines.empty() ? 0.f : float(hintLines.size()) * 26.f + 4.f;
    ui.NextLabel(hint.empty() ? label : label + ", " + hint);
    const bool changed = ui.Check(id, {c.x - 8, c.y, c.w + 8, 48 + hintH}, label, value, enabled);
    if (!hintLines.empty()) ui.R().DrawWrappedLines(hintLines, {c.x + 4, c.y + 42, textW, hintH}, 20, enabled ? kMuted : kFaint, Face::Medium, 26);
    c.bottom = std::max(c.bottom, c.y + 48.f + hintH);
    c.y += 50 + hintH;
    return changed;
}

// Options in a tidy grid, for when they don't fit on one line.
bool RadioGrid(Ui& ui, Column& c, const char* id, const std::string& name, const std::vector<std::string>& options, int& selected, int cols, bool enabled = true) {
    if (options.empty() || cols <= 0) return false;
    bool changed = false;
    const float w = c.w / cols;
    for (size_t i = 0; i < options.size(); i++) {
        char cid[64];
        std::snprintf(cid, sizeof(cid), "%s#%zu", id, i);
        ui.NextLabel(name);
        if (ui.Radio(cid, {c.x - 8 + (i % size_t(cols)) * w, c.y + (i / size_t(cols)) * 46, w - 8, 46}, options[i], selected == int(i), {}, enabled) && enabled) {
            selected = int(i);
            changed = true;
        }
    }
    const size_t rows = (options.size() + size_t(cols) - 1) / size_t(cols);
    c.bottom = std::max(c.bottom, c.y + float(rows) * 46.f - 3.f);
    c.y += rows * 46 + 6;
    return changed;
}

// Options side by side as chips, wrapping to the next line.
bool RadioLine(Ui& ui, Column& c, const char* id, const std::string& name, const std::vector<std::string>& options, int& selected, bool enabled = true) {
    if (options.empty()) return false;
    bool changed = false;
    float x = c.x;
    for (size_t i = 0; i < options.size(); i++) {
        // The chip pads its label on both sides; measured bolder than it's drawn, so it never clips.
        const float w = std::max(64.f, ui.R().Measure(options[i], 21, Face::SemiBold) + 44.f);
        if (x > c.x && x + w > c.x + c.w) {
            x = c.x;
            c.y += 50;
        }
        const float rectW = std::min(w, c.x + c.w - x);
        char cid[64];
        std::snprintf(cid, sizeof(cid), "%s#%zu", id, i);
        ui.NextLabel(name);
        if (ui.Radio(cid, {x, c.y, rectW, 46}, options[i], selected == int(i), {}, enabled) && enabled) {
            selected = int(i);
            changed = true;
        }
        x += w + 8;
    }
    c.bottom = std::max(c.bottom, c.y + 43.f);
    c.y += 52;
    return changed;
}

bool BarRow(Ui& ui, Column& c, const char* id, const std::string& name, float& value, float min, float max, float step, const std::string& text, bool enabled = true, float mark = -1) {
    UiRenderer& R = ui.R();
    // The value rides in a pill on the right; while the handle is held the pill lights up in
    // the accent colour, so it's clear which slider is moving when the change lands on release.
    const float pillW = std::max(52.f, R.Measure(text, 21, Face::SemiBold) + 24.f);
    const float pillH = 28.f;
    if (!name.empty()) ui.NextLabel(name);
    const bool changed = ui.Bar(id, {c.x, c.y + 22, c.w, 50}, value, min, max, step, text, enabled, mark);
    const bool held = enabled && ui.IsHeld(id);
    const bool hot = enabled && ui.IsHot(id);
    R.TextIn(name, {c.x, c.y, std::max(60.f, c.w - pillW - 12.f), pillH}, 21,
             enabled ? (held || hot ? kText : kMuted) : kFaint, Face::Medium);
    const Rect pill{c.x + c.w - pillW, c.y, pillW, pillH};
    if (held) {
        R.RectFill(pill.Inset(-2.5f), kAccent.WithAlpha(0.18f), pillH * 0.5f + 2.5f);
        R.RectBorder(pill, kAccentSubtle, pillH * 0.5f, kAccent, 1.5f);
    } else {
        R.RectBorder(pill, kSurfaceElevated, pillH * 0.5f, hot ? kAccent.WithAlpha(0.55f) : kBorderSubtle, 1.5f);
    }
    R.TextIn(text, pill, 20, !enabled ? kMuted : held ? kAccent : kText, Face::SemiBold, Align::Center);
    c.bottom = std::max(c.bottom, c.y + 61.f);
    c.y += 84;
    return changed;
}

// One card open at a time. Its plate is drawn behind its contents at the height the same card
// had on the previous frame, so a page lays its controls out once per frame as usual and a
// card still grows or shrinks with them. Height cache is keyed by id and column width.
struct CardFrame {
    Column outer;
    uint64_t key = 0;
    float top = 0.f;
    float height = 0.f;
};

CardFrame g_card;
std::map<uint64_t, float> g_cardHeights;

uint64_t CardKey(const char* id, float w) {
    uint64_t h = 1469598103934665603ULL;
    for (const char* p = id; *p; p++) h = (h ^ uint64_t(static_cast<unsigned char>(*p))) * 1099511628211ULL;
    return (h ^ uint64_t(int(w))) * 1099511628211ULL;
}

// Opens a card around the rest of the column: header with an accent tick, icon and title,
// a hairline under it, then the column moved inside the padding.
void OpeningCard(Ui& ui, Column& c, const char* id, const std::string& title, const char* icon = nullptr) {
    UiRenderer& R = ui.R();
    CardFrame& f = g_card;
    f.outer = c;
    f.key = CardKey(id, c.w);
    f.top = c.y;
    const auto it = g_cardHeights.find(f.key);
    f.height = it != g_cardHeights.end() ? it->second : 0.f;
    const Rect box{c.x, f.top, c.w, f.height};
    if (f.height > 1.f) {
        CardShadow(ui, box);
        R.RectBorder(box, kSurface, kCardRadius, kBorderSubtle, 1.5f);
    }
    const float hy = f.top + 14.f;
    R.RectFill({c.x + 16.f, hy + 4.f, 4.f, 22.f}, kAccent, 2.f);
    if (icon) {
        R.Circle(c.x + 38.f, hy + 15.f, 14.f, kAccentSubtle);
        R.Icon(icon, c.x + 38.f, hy + 15.f, 19.f, kAccent);
    }
    const float titleX = c.x + (icon ? 60.f : 30.f);
    R.TextIn(title, {titleX, hy - 2.f, std::max(40.f, c.x + c.w - 18.f - titleX), 34.f}, 23, kText, Face::SemiBold);
    R.RectFill({c.x + 16.f, hy + 38.f, c.w - 32.f, 1.f}, kLine);
    c.x += 18.f;
    c.w -= 36.f;
    c.y = hy + 50.f;
    c.started = true;
    c.bottom = c.y;
}

// Closes the open card, records its height for the next frame and puts the column back below it.
void ClosingCard(Ui& ui, Column& c) {
    (void)ui;
    CardFrame& f = g_card;
    g_cardHeights[f.key] = std::max(60.f, c.bottom - f.top + 16.f);
    c = f.outer;
    c.y = f.top + f.height + 16.f;
    c.started = true;
    c.bottom = std::max(c.bottom, f.top + f.height);
}

// A rounded status badge with a leading icon, or a dot when the icon is "dot".
// Returns its full width so callers can lay out beside it.
float Pill(Ui& ui, float x, float y, const std::string& text, const Color& bg, const Color& fg, const Color& border = Color(0, 0, 0, 0), const char* icon = nullptr, float size = 19.f, float h = 30.f, float maxW = 0.f) {
    UiRenderer& R = ui.R();
    const bool dot = icon && std::strcmp(icon, "dot") == 0;
    const float lead = icon ? 24.f : 0.f;
    const float fullW = R.Measure(text, size, Face::SemiBold);
    float tw = fullW;
    if (maxW > 0.f) tw = std::min(tw, std::max(24.f, maxW - lead - 24.f));
    const std::string shown = fullW > tw + 0.5f ? R.Ellipsize(text, tw, size, Face::SemiBold) : text;
    const float w = tw + lead + 24.f;
    const Rect box{x, y, w, h};
    if (border.a > 0.001f) R.RectBorder(box, bg, h * 0.5f, border, 1.5f);
    else R.RectFill(box, bg, h * 0.5f);
    if (dot) {
        R.Circle(x + 15.f, y + h * 0.5f, 4.f, fg);
        R.TextIn(shown, {x + 12.f + lead, y, tw + 4.f, h}, size, fg, Face::SemiBold);
    } else {
        if (icon) R.Icon(icon, x + 12.f + 9.f, y + h * 0.5f, 19.f, fg);
        R.TextIn(shown, {x + 12.f + lead, y, tw + 4.f, h}, size, fg, Face::SemiBold);
    }
    return w;
}

// An inline warning strip: semantic tint, a colour bar on the left, an icon and wrapped text.
void Callout(Ui& ui, Column& c, const std::string& text, const Color& tone = kWarn, const Color& bg = kWarnBg, const char* icon = "warning") {
    UiRenderer& R = ui.R();
    const float padX = 14.f;
    const float textX = c.x + padX + (icon ? 30.f : 0.f);
    const float textW = std::max(60.f, c.x + c.w - textX - padX);
    const std::vector<std::string> bodyLines = R.WrapLines(text, textW, 20, Face::Medium, 26);
    const float bodyH = float(bodyLines.size()) * 26.f;
    const Rect box{c.x, c.y + 2.f, c.w, bodyH + 20.f};
    R.RectBorder(box, bg, kRadius, tone.WithAlpha(0.38f), 1.5f);
    R.RectFill({box.x, box.y + 8.f, 4.f, box.h - 16.f}, tone, 2.f);
    if (icon) R.Icon(icon, box.x + padX + 10.f, box.y + box.h * 0.5f, 22.f, tone);
    R.DrawWrappedLines(bodyLines, {textX, box.y + 10.f, textW, bodyH + 4.f}, 20, kText, Face::Medium, 26);
    c.bottom = std::max(c.bottom, box.Bottom());
    c.y = box.Bottom() + 10.f;
}

// The 4 s press-again countdown, drawn in the bottom of an armed button. Only an armed button
// asks the canvas to keep redrawing, and only for the seconds the countdown lasts.
void ArmBar(Ui& ui, const Rect& btn, float armedAt, float window = 4.f) {
    const float elapsed = ui.Time() - armedAt;
    if (elapsed < 0.f || elapsed >= window) return;
    ui.RequestRedraw();
    const float rem = 1.f - elapsed / window;
    const float inset = 10.f;
    const float full = std::max(0.f, btn.w - inset * 2.f);
    const float y = btn.Bottom() - 9.f;
    ui.R().RectFill({btn.x + inset, y, full, 4.f}, kOnDanger.WithAlpha(0.28f), 2.f);
    ui.R().RectFill({btn.x + inset, y, full * rem, 4.f}, kOnDanger.WithAlpha(0.92f), 2.f);
}

// Small coloured state dot.
void Dot(Ui& ui, float cx, float cy, float r, const Color& c) { ui.R().Circle(cx, cy, r, c); }

// A pair of lines: a small label over its value, bounded to maxW to prevent adjacent overlaps.
// The same line the PC draws (threshold unchanged); A22: judged on the panel's EMA
// (LatencyDisplayMs), not the raw 1 s window average the diagnostics keep.
bool PoorLatency(double latencyMs) { return std::isfinite(latencyMs) && latencyMs >= 80; }
bool PoorFrameRate(const App::Stats& s, float wanted) {
    const double shown = s.fps + s.generatedFps;
    return std::isfinite(shown) && std::isfinite(wanted) && shown > 0 && wanted > 0 && shown < wanted * 0.9f;
}

// ---- Pages of the main panel ----------------------------------------------------

enum Page { kComputers, kGames, kVrGames, kDesktop, kEnvironment, kControllers, kGeneral, kAccount, kHelp, kPageCount };

int g_page = kComputers;

bool Connected(App& app) { return app.CurrentMode() == Mode::Desktop || app.CurrentMode() == Mode::LaunchingVr || app.CurrentMode() == Mode::Vr; }

// Address entry and manual lookup state of the Computers page. Namespace scope so leaving the
// page or connecting clears it: a half-typed address or a "looking for PC" banner must not
// reappear on a later visit.
bool g_enteringAddress = false;
bool g_addressValid = true;
std::string g_address;
std::string g_lookingAt;
float g_lookingSince = 0;
size_t g_entriesWhenLooking = 0;

// Two-press arm timers. The panel, the dock and the VR overlay keep their own, so a first
// press on one surface never turns the button on another into a one-press disconnect.
float g_disconnectArmedPage = -100.f;
float g_disconnectArmedDock = -100.f;
float g_disconnectArmedOverlay = -100.f;
float g_stopSteamVrArmed = -100.f;
std::string g_takeOverId;
float g_takeOverAt = -100.f;
float g_signOutArmed = -100.f;

void ResetComputersFlow() {
    g_enteringAddress = false;
    g_addressValid = true;
    g_lookingAt.clear();
    g_entriesWhenLooking = 0;
    g_takeOverId.clear();
    g_takeOverAt = -100.f;
}

void ResetDisconnectArmed() { g_disconnectArmedPage = g_disconnectArmedDock = g_disconnectArmedOverlay = -100.f; }

// Slider drags defer saving until the trigger is released. If the page switches or the panel
// or VR overlay is hidden while a flag is still set, the release lands on a control that is no
// longer built, so the pending write is flushed from BuildDock instead.
bool g_vrQualityDirty = false;
float g_dragVrScale = -1.f;
float g_dragVrBitrate = -1.f;
float g_dragVrFoveaSize = -1.f;
float g_dragVrFoveaPeriph = -1.f;
bool g_ctrlDeadzoneDirty = false;
bool g_desktopSaveDirty = false;
bool g_envSaveDirty = false;
bool g_generalSaveDirty = false;
bool g_generalStreamDirty = false;
bool g_vrVolDirty = false;
bool g_vrMicVolDirty = false;

void FlushVrQualitySettings(App& app) {
    bool changed = false;
    auto& s = app.Settings();
    if (g_dragVrScale >= 0.f) {
        const float clamped = std::clamp(g_dragVrScale, kMinVrScale, kMaxVrScale);
        if (std::fabs(s.vrScale - clamped) > 0.001f) {
            s.SetVrScale(clamped);
            changed = true;
        }
        g_dragVrScale = -1.f;
    }
    if (g_dragVrBitrate >= 0.f) {
        const int nextMbps = std::clamp(int(std::round(g_dragVrBitrate)), rc::bounds::kVrBitrateMin, rc::bounds::kVrBitrateMax);
        if (s.vrBitrateMbps != nextMbps) {
            s.vrBitrateMbps = nextMbps;
            changed = true;
        }
        g_dragVrBitrate = -1.f;
    }
    if (g_dragVrFoveaSize >= 0.f) {
        const float nextVal = g_dragVrFoveaSize <= 0.16f ? 0.0f : std::clamp(std::round(g_dragVrFoveaSize * 20.f) / 20.f, 0.20f, 0.80f);
        if (std::fabs(s.foveaSize - nextVal) > 0.001f) {
            s.foveaSize = nextVal;
            changed = true;
        }
        g_dragVrFoveaSize = -1.f;
    }
    if (g_dragVrFoveaPeriph >= 0.f) {
        const float nextVal = g_dragVrFoveaPeriph <= 0.21f ? 0.0f : std::clamp(std::round(g_dragVrFoveaPeriph * 20.f) / 20.f, 0.25f, 0.80f);
        if (std::fabs(s.foveaPeriphery - nextVal) > 0.001f) {
            s.foveaPeriphery = nextVal;
            changed = true;
        }
        g_dragVrFoveaPeriph = -1.f;
    }
    if (changed) {
        g_vrQualityDirty = false;
        app.ApplyStreamSettings();
        return;
    }
    if (!g_vrQualityDirty) return;
    g_vrQualityDirty = false;
    app.SaveSettings();
}

void FlushPendingSaves(App& app) {
    const bool homeShown = app.IsVisible("home");
    if (!homeShown) {
        g_disconnectArmedPage = -100.f;
        g_signOutArmed = -100.f;
    }
    if (!homeShown || g_page != kVrGames) FlushVrQualitySettings(app);
    if (g_ctrlDeadzoneDirty && (!homeShown || g_page != kControllers)) {
        g_ctrlDeadzoneDirty = false;
        app.SaveSettings();
    }
    if (g_desktopSaveDirty && (!homeShown || g_page != kDesktop)) {
        g_desktopSaveDirty = false;
        app.SaveSettings();
    }
    if (g_envSaveDirty && (!homeShown || g_page != kEnvironment)) {
        g_envSaveDirty = false;
        app.SaveSettings();
    }
    if (g_generalStreamDirty && (!homeShown || g_page != kGeneral)) {
        g_generalStreamDirty = false;
        g_generalSaveDirty = false;
        app.ApplyStreamSettings();
    } else if (g_generalSaveDirty && (!homeShown || g_page != kGeneral)) {
        g_generalSaveDirty = false;
        app.SaveSettings();
    }
    if (!app.IsVisible("vr-overlay")) {
        if (g_vrVolDirty) {
            g_vrVolDirty = false;
            app.SaveSettings();
        }
        if (g_vrMicVolDirty) {
            g_vrMicVolDirty = false;
            app.ApplyStreamSettings();
        }
    }
}

void ShowPage(App& app, int page) {
    page = std::clamp(page, 0, kPageCount - 1);
    if (page == kGames && Connected(app)) app.RequestGames();
    if (page != g_page) {
        if (g_page == kComputers) {
            g_disconnectArmedPage = -100.f;
            ResetComputersFlow();
        }
        if (g_page == kAccount) g_signOutArmed = -100.f;
        if (page == kComputers && Connected(app)) ResetComputersFlow();
    }
    g_page = page;
}

struct PcEntry {
    std::string id;
    std::string name;
    std::string detail;
    bool lan = false;
    bool online = false;
    bool busy = false;
    DiscoveredPc lanInfo;
    CloudPc cloudInfo;
};

// One line of big type, then what to do about it, at the top left of the page. Returns where
// the page can go on.
float Message(Ui& ui, const Rect& b, const std::string& title, const std::string& text = {}, const Color& titleColor = kText, bool busy = false) {
    UiRenderer& R = ui.R();
    const float top = b.y;
    R.Text(title, b.x, top, 28, titleColor, Face::SemiBold);
    if (busy) ui.Spinner(b.x + R.Measure(title, 28, Face::SemiBold) + 34, top + 16, 16, kText);
    float y = top + 48;
    // A line is kept for the text either way, so a button below doesn't move when it changes.
    y += text.empty() ? 30 : R.WrapText(text, {b.x, y, std::min(b.w, 800.f), 200}, 21, kMuted, Face::Medium, 30);
    return y + 20;
}

// A state panel: icon badge, headline and note, with room reserved under them for controls
// the caller draws at (x, y). The card's height is worked out up front, so it never lags.
struct StatusBox {
    Rect card;
    float x, y, w;
};

StatusBox StatusCard(Ui& ui, const Rect& b, const char* icon, const std::string& title, const std::string& text, float extraH, const Color& titleTone = kText, bool busy = false) {
    UiRenderer& R = ui.R();
    const float w = std::min(b.w, 780.f);
    const float innerX = 98.f;
    const float innerW = std::max(120.f, w - innerX - 28.f);
    const std::vector<std::string> textLines = text.empty() ? std::vector<std::string>{} : R.WrapLines(text, innerW, 21, Face::Medium, 29);
    const float textH = float(textLines.size()) * 29.f;
    const float textTop = 76.f;
    const float contentTop = textTop + textH + (text.empty() ? 10.f : 12.f);
    const float h = contentTop + extraH + 22.f;
    const Rect box{b.x, b.y, w, h};
    CardShadow(ui, box);
    R.RectBorder(box, kSurface, kCardRadius, kBorderSubtle, 1.5f);
    const bool plain = titleTone.r == kText.r && titleTone.g == kText.g && titleTone.b == kText.b;
    R.RectFill({box.x + 26, box.y + 22, 56, 56}, kSurfaceElevated, 28);
    R.Icon(icon, box.x + 54, box.y + 50, 28, plain ? kAccent : titleTone);
    const float tx = box.x + innerX;
    const float titleW = std::max(60.f, innerW - (busy ? 44.f : 0.f));
    R.TextIn(title, {tx, box.y + 26, titleW, 48}, 28, titleTone, Face::SemiBold);
    if (busy) {
        const float offset = std::min(R.Measure(title, 28, Face::SemiBold), std::max(0.f, titleW - 36.f));
        ui.Spinner(tx + offset + 24.f, box.y + 50, 14, kAccent);
    }
    if (!textLines.empty()) R.DrawWrappedLines(textLines, {tx, box.y + textTop, innerW, textH + 4.f}, 21, kMuted, Face::Medium, 29);
    return {box, tx, box.y + contentTop, innerW};
}

// One computer in a list: every state uses the same positions, so nothing jumps between them.
constexpr float kPcRowH = 104;

void PageComputers(Ui& ui, const Rect& body) {
    App& app = *g_app;
    UiRenderer& R = ui.R();
    const auto state = app.Account().State();
    const auto clientState = app.Client().GetState();

    // ---- connected ----
    if (Connected(app)) {
        ResetComputersFlow();
        const bool slowLink = PoorLatency(app.LatencyDisplayMs());  // A22: the smoothed value
        const bool armed = ui.Time() - g_disconnectArmedPage < 4.f;
        const char* transport = app.Client().IsVpn() ? "vpn_lock" : app.Client().IsRemote() ? "cloud" : "wifi";
        const std::string detail = slowLink ? (app.Client().IsVpn() ? Tr("net.slowVpn") : app.Client().IsRemote() ? Tr("net.slowInternet") : Tr("net.slowLocal"))
                                            : app.Client().IsVpn() ? Tr("net.throughVpn") : app.Client().IsRemote() ? Tr("net.overInternet") : Tr("net.connected");
        const Color linkTone = slowLink ? kWarn : kGood;
        const float heroH = 124;
        const Rect hero{body.x, body.y, body.w, heroH};
        CardShadow(ui, hero);
        R.RectBorder(hero, kSurface, kCardRadius, kBorderSubtle, 1.5f);
        R.RectFill({hero.x + 14, hero.y + 18, 4, hero.h - 36}, linkTone, 2.f);
        R.RectFill({hero.x + 30, hero.y + 32, 60, 60}, kSurfaceElevated, 30.f);
        R.Icon(transport, hero.x + 60, hero.y + 62, 30, linkTone);
        const float nameX = hero.x + 108;
        // Disconnect lives alone in the hero's far corner: it is the one destructive control on
        // this page and it used to share a row with "back to VR", where a mis-aim ended the
        // session. The name and the link pill stop short of it.
        const std::string disLabel = armed ? Tr("btn.disconnectAgain") : Tr("btn.disconnect");
        const float disW = std::min(240.f, std::max(ButtonWidth(ui, disLabel), ButtonWidth(ui, Tr("btn.pressAgain"))) + 36.f);
        const Rect disBtn{hero.Right() - 16.f - disW, hero.y + 14.f, disW, 44.f};
        const float nameW = std::max(120.f, disBtn.x - 16.f - nameX);
        R.TextIn(app.Client().ServerName(), {nameX, hero.y + 22, nameW, 38}, 26, kText, Face::SemiBold);
        Pill(ui, nameX, hero.y + 68, detail, slowLink ? kWarnBg : kGoodBg, linkTone, Color(0, 0, 0, 0), "dot", 19.f, 30.f, nameW);
        if (ui.Button("pc-disconnect", disBtn, disLabel, armed ? "warning" : "logout",
                      armed ? ButtonStyle::Danger : ButtonStyle::Secondary)) {
            if (armed) {
                g_disconnectArmedPage = -100.f;
                app.Disconnect();
            } else {
                g_disconnectArmedPage = ui.Time();
            }
        }
        if (armed) ArmBar(ui, disBtn, g_disconnectArmedPage);
        // Session row first: the two actions you reach for mid-session. The view row under it
        // holds the screen and keyboard toggles.
        ButtonRow b{body.x, hero.Bottom() + 16};
        // Clamped to the page: two buttons in a long locale used to be able to run off the panel.
        b.maxRight = body.Right();
        if (b.Add(ui, "pc-steamvr", app.VrRunning() ? Tr("btn.backToVr") : Tr("btn.startSteamvr"), ButtonStyle::Primary, true,
                  app.VrRunning() ? "view_in_ar" : "rocket_launch"))
            app.LaunchSteamVr();
        if (app.VrRunning() && app.CurrentMode() == Mode::Desktop) {
            const bool stopArmed = ui.Time() - g_stopSteamVrArmed < 4.f;
            if (b.Add(ui, "pc-stop-steamvr", stopArmed ? Tr("btn.pressAgain") : Tr("dock.stopSteamvr"),
                      stopArmed ? ButtonStyle::Danger : ButtonStyle::Secondary, true, "power_settings_new")) {
                if (stopArmed) {
                    g_stopSteamVrArmed = -100.f;
                    app.StopSteamVr();
                } else {
                    g_stopSteamVrArmed = ui.Time();
                }
            }
            if (stopArmed) ArmBar(ui, b.last, g_stopSteamVrArmed);
        }
        ButtonRow viewRow{body.x, b.y + 54.f + 10.f};
        viewRow.maxRight = body.Right();
        const bool monitorsShown = app.MonitorsVisible();
        if (viewRow.Add(ui, "pc-screens", monitorsShown ? Tr("menu.hideScreens") : Tr("menu.showScreens"),
                        ButtonStyle::Secondary, true, "visibility"))
            app.ShowMonitors(!monitorsShown);
        if (viewRow.Add(ui, "pc-keyboard", Tr("dock.keyboard"), ButtonStyle::Secondary, true, "keyboard"))
            app.SummonKeyboard();
        // The three headline numbers (round trip, decode, picture) are gone from the page: the
        // bottom strip already shows latency, fps and bitrate, and the two rows of cards repeated
        // each other while pushing the session buttons into a wall of chrome.
        return;
    }

    // ---- connecting / approval ----
    if (app.CurrentMode() == Mode::Connecting || app.Reconnecting()) {
        const bool approval = clientState == StreamClient::State::WaitingApproval;
        const std::string title = approval ? Tr("computers.waitingPc")
                                  : app.Reconnecting() ? Tr("computers.reconnecting")
                                                       : Trf("computers.connectingTo", {{"name", app.Client().ServerName()}});
        const std::string text = approval ? Tr("computers.approvalHint")
                                 : app.Reconnecting() ? Tr("computers.reconnectingText")
                                                      : app.Client().StatusText();
        const StatusBox sb = StatusCard(ui, body, approval ? "lock" : "hourglass_top", title, text, 54.f, kText, true);
        ButtonRow b{sb.x, sb.y};
        if (b.Add(ui, "cancel", Tr("btn.cancel"))) {
            app.DismissProblem();
            app.Disconnect();
        }
        return;
    }

    Rect list = body;
    // What went wrong with the last connection stays until it's dealt with.
    if (!app.ConnectionProblem().empty()) {
        const float dismissW = std::max(130.f, ButtonWidth(ui, Tr("btn.dismiss")));
        const float retryW = app.CanRetry() ? ButtonWidth(ui, Tr("btn.tryAgain")) + 36.f : 0.f;
        const float btnsW = dismissW + (retryW > 0.f ? retryW + 10.f : 0.f);
        const float textX = body.x + 64.f;
        const float textW = std::max(220.f, body.w - 64.f - btnsW - 26.f);
        const std::string& problem = app.ConnectionProblem();
        const std::vector<std::string> problemLines = R.WrapLines(problem, textW, 21, Face::Medium, 28);
        const float bodyH = float(problemLines.size()) * 28.f;
        const float boxH = 20.f + 38.f + bodyH + 20.f;
        const Rect box{body.x, body.y, body.w, boxH};
        CardShadow(ui, box, kCardRadius, 12.f);
        R.RectBorder(box, kDangerBg, kCardRadius, kDanger.WithAlpha(0.45f), 1.5f);
        R.RectFill({box.x + 14, box.y + 16, 4, box.h - 32}, kDanger, 2.f);
        R.Icon("error", box.x + 42, box.y + 38, 28, kDanger);
        R.TextIn(Tr("computers.couldntConnect"), {textX, box.y + 18, textW, 40}, 28, kDanger, Face::SemiBold);
        R.DrawWrappedLines(problemLines, {textX, box.y + 58, textW, bodyH + 4}, 21, kText, Face::Medium, 28);
        const float btnY = box.y + (box.h - 54) * 0.5f;
        const float right = box.Right() - 18.f;
        if (ui.Button("dismiss", {right - dismissW, btnY, dismissW, 54}, Tr("btn.dismiss"))) app.DismissProblem();
        if (app.CanRetry() && ui.Button("retry", {right - dismissW - 10.f - retryW, btnY, retryW, 54}, Tr("btn.tryAgain"), "refresh", ButtonStyle::Primary)) app.RetryConnection();
        const float used = box.h + 18.f;
        list.y += used;
        list.h -= used;
    }

    // ---- PC list ----
    bool& enteringAddress = g_enteringAddress;
    bool& addressValid = g_addressValid;
    std::string& address = g_address;
    std::string& lookingAt = g_lookingAt;
    float& lookingSince = g_lookingSince;
    size_t& entriesWhenLooking = g_entriesWhenLooking;
    std::vector<PcEntry> entries;
    bool lookingFound = false;
    for (const auto& pc : app.Lan().List()) {
        PcEntry e;
        e.id = pc.serverId;
        e.name = pc.name;
        e.lan = true;
        e.online = true;
        e.busy = pc.busy;
        e.detail = pc.viaUsb ? Tr("pcDetail.usb") : pc.viaVpn ? Tr("pcDetail.vpn") : Tr("pcDetail.lan");
        e.lanInfo = pc;
        if (!lookingAt.empty() && pc.address.IpString() == lookingAt) lookingFound = true;
        entries.push_back(e);
    }
    for (const auto& pc : app.Account().Pcs()) {
        bool dup = false;
        for (auto& e : entries)
            if (e.id == pc.id) dup = true;
        if (dup) continue;
        PcEntry e;
        e.id = pc.id;
        e.name = pc.name;
        e.online = pc.online;
        e.busy = pc.busy;
        e.detail = pc.online ? Tr("pcDetail.remote") : Tr("pcDetail.offlineHint");
        e.cloudInfo = pc;
        entries.push_back(e);
    }

    const float searching = app.TimeOnHomeWithoutPcs(entries.empty());
    // The address that was typed turned up: match it by IP, not only by list growth (another
    // PC leaving at the same moment would keep the count unchanged and the banner up forever).
    if (lookingFound || entries.size() > entriesWhenLooking) lookingAt.clear();
    auto openAddress = [&] {
        enteringAddress = true;
        addressValid = true;
        address = app.Settings().manualPc;
        g_takeOverId.clear();
        g_takeOverAt = -100.f;
    };
    if (enteringAddress) {
        // Number pad for networks that block discovery (guest Wi-Fi, some mesh systems).
        const float y = Message(ui, list, Tr("computers.enterAddressTitle"), Tr("computers.enterAddressText"));
        const float kw = 124, kh = 56, padW = 3 * kw + 16;
        const Rect field{list.x, y, padW, 58};
        R.RectBorder(field, kSurfaceElevated, kRadius, addressValid ? kAccent : kWarn, 2.f);
        if (address.empty()) R.TextIn("192.168.1.x", {field.x + 16, field.y, field.w - 32, field.h}, 28, kFaint, Face::Medium);
        else R.TextIn(address, {field.x + 16, field.y, field.w - 16 - 48, field.h}, 28, kText, Face::SemiBold);
        if (!address.empty()) {
            const Rect clear{field.Right() - 48, field.y + 8, 42, 42};
            ui.NextLabel(Tr("a11y.clear"));
            if (ui.IconButton("pad-clear", clear, "close")) {
                address.clear();
                addressValid = true;
            }
        }
        static const char* keys[4][3] = {{"1", "2", "3"}, {"4", "5", "6"}, {"7", "8", "9"}, {".", "0", "<"}};
        for (int row = 0; row < 4; row++) {
            for (int col = 0; col < 3; col++) {
                const std::string k = keys[row][col];
                const Rect kr{list.x + col * (kw + 8), y + 68 + row * (kh + 6), kw, kh};
                const std::string id = "pad-" + k;
                const bool back = k == "<";
                if (back) ui.NextLabel(Tr("a11y.backspace"));
                if (ui.Button(id.c_str(), kr, back ? "" : k, back ? "backspace" : nullptr, ButtonStyle::Secondary, true, 30)) {
                    if (back) {
                        if (!address.empty()) { address.pop_back(); addressValid = true; }
                    } else if (address.size() < 15) {
                        address += k;
                        addressValid = true;
                    }
                }
            }
        }
        // The actions stay beside the pad, where they fit whatever came above it.
        const float ax = list.x + padW + 24;
        if (ui.Button("pad-ok", {ax, y, 240, 58}, Tr("btn.lookForPc"), "search", ButtonStyle::Primary, !address.empty())) {
            // Four numbers from 0 to 255; anything else can't be a PC on this network.
            int a = -1, b = -1, c = -1, d = -1;
            char rest = 0;
            const int parts = std::sscanf(address.c_str(), "%d.%d.%d.%d%c", &a, &b, &c, &d, &rest);
            addressValid = parts == 4 && a >= 0 && a <= 255 && b >= 0 && b <= 255 && c >= 0 && c <= 255 && d >= 0 && d <= 255;
            if (addressValid) {
                app.SetManualPc(address);
                enteringAddress = false;
                lookingAt = address;
                lookingSince = app.Time();
                entriesWhenLooking = entries.size();
            }
        }
        if (ui.Button("pad-cancel", {ax, y + 68, 240, 56}, Tr("btn.cancel"))) {
            enteringAddress = false;
            addressValid = true;
        }
        if (!addressValid) {
            Column ec{ax, y + 140, std::max(60.f, list.Right() - ax)};
            Callout(ui, ec, Tr("computers.badAddress"), kWarn, kWarnBg, "warning");
        }
        return;
    }
    if (entries.empty() && !lookingAt.empty()) {
        if (app.Time() - lookingSince < 8.f) {
            const StatusBox sb = StatusCard(ui, list, "search", Trf("computers.lookingAt", {{"address", lookingAt}}), {}, 54.f, kText, true);
            ButtonRow b{sb.x, sb.y};
            if (b.Add(ui, "manual-cancel", Tr("btn.cancel"), ButtonStyle::Secondary, true, "close")) lookingAt.clear();
        } else {
            const StatusBox sb = StatusCard(ui, list, "wifi_off", Trf("computers.noAnswer", {{"address", lookingAt}}), Tr("computers.noAnswerHint"), 54.f, kWarn);
            ButtonRow b{sb.x, sb.y};
            if (b.Add(ui, "manual-again", Tr("btn.changeAddress"), ButtonStyle::Primary)) {
                openAddress();
                lookingAt.clear();
            }
            if (b.Add(ui, "manual-done", Tr("btn.back"))) lookingAt.clear();
        }
        return;
    }
    if (entries.empty()) {
        ButtonRow b{list.x, 0};
        if (searching > 15.f) {
            const std::string getIt = Trf("computers.getIt", {{"site", rc::kDownloadSite}});
            const std::string checks[] = {getIt, Tr("computers.check1"), Tr("computers.check2")};
            const float cardW = std::min(list.w, 780.f);
            const float textW = std::max(120.f, cardW - 98.f - 28.f - 42.f);
            std::vector<std::string> checkLines[3];
            float checksH = 0.f;
            for (int i = 0; i < 3; i++) {
                checkLines[i] = R.WrapLines(checks[i], textW, 21, Face::Medium, 30);
                checksH += std::max(30.f, float(checkLines[i].size()) * 30.f) + 12.f;
            }
            const StatusBox sb = StatusCard(ui, list, "search", Tr("computers.stillLooking"), {}, checksH + 54.f + 8.f, kText, true);
            float y = sb.y;
            for (int i = 0; i < 3; i++) {
                R.Circle(sb.x + 15, y + 15, 15, kAccentSubtle);
                R.TextIn(std::to_string(i + 1), {sb.x, y, 30, 30}, 20, kAccent, Face::SemiBold, Align::Center);
                const float lh = WrappedFitsHeight(checkLines[i].size(), 150.f, 30.f)
                                     ? R.DrawWrappedLines(checkLines[i], {sb.x + 42, y, textW, 150}, 21, kMuted, Face::Medium, 30)
                                     : R.WrapText(checks[i], {sb.x + 42, y, textW, 150}, 21, kMuted, Face::Medium, 30);
                y += std::max(30.f, lh) + 12.f;
            }
            b = ButtonRow{sb.x, y + 2};
        } else {
            const StatusBox sb = StatusCard(ui, list, "search", Tr("computers.looking"), Tr("computers.lookingHint"), 54.f, kText, true);
            b = ButtonRow{sb.x, sb.y};
        }
        if (b.Add(ui, "manual", Tr("btn.enterAddress"), ButtonStyle::Primary, true, "keyboard")) openAddress();
        if (state != Cloud::SignInState::SignedIn && b.Add(ui, "signin-empty", Tr("btn.signinOtherNetworks"), ButtonStyle::Secondary, true, "cloud"))
            ShowPage(app, kAccount);
        return;
    }

    // The address someone typed gets its answer here, above what's already listed.
    if (!lookingAt.empty()) {
        const bool still = app.Time() - lookingSince < 8.f;
        const std::string lookTitle = still ? Trf("computers.lookingAt", {{"address", lookingAt}})
                                            : Trf("computers.noAnswer", {{"address", lookingAt}});
        const float againW = ButtonWidth(ui, Tr("btn.changeAddress")) + 36.f;
        const float lookCancelW = std::max(130.f, ButtonWidth(ui, Tr("btn.dismiss")));
        const float bandH = 68.f;
        const float innerX = list.x + 20.f;
        const float titleX = innerX + 36.f;
        const float lookTextW = std::max(120.f, still ? list.w - 50.f - 90.f
                                                      : list.w - 44.f - againW - lookCancelW - 10.f - 16.f);
        const Rect lookBand{list.x, list.y, list.w, bandH};
        CardShadow(ui, lookBand, kCardRadius, 10.f);
        R.RectBorder(lookBand, kSurface, kCardRadius, still ? kBorderSubtle : kWarn.WithAlpha(0.5f), 1.5f);
        R.Icon(still ? "search" : "wifi_off", innerX + 12.f, list.y + bandH * 0.5f, 24.f, still ? kAccent : kWarn);
        R.TextIn(lookTitle, {titleX, list.y, lookTextW, bandH}, 22, still ? kText : kWarn, Face::SemiBold);
        if (still) {
            const float spinOffset = std::min(R.Measure(lookTitle, 22, Face::SemiBold), lookTextW);
            ui.Spinner(titleX + spinOffset + 24.f, list.y + bandH * 0.5f, 13, kAccent);
        } else {
            const float lookCancelX = list.Right() - 14.f - lookCancelW;
            if (ui.Button("look-again", {lookCancelX - 10.f - againW, list.y + (bandH - 54) * 0.5f, againW, 54}, Tr("btn.changeAddress"), "refresh", ButtonStyle::Primary)) {
                openAddress();
                lookingAt.clear();
            }
            if (ui.Button("look-cancel", {lookCancelX, list.y + (bandH - 54) * 0.5f, lookCancelW, 54}, Tr("btn.dismiss"))) lookingAt.clear();
        }
        list.y += bandH + 14;
        list.h -= bandH + 14;
    }
    // The one you'd most likely want stands out: the last one used, or else the first free one.
    std::string likeliest;
    for (const auto& e : entries) {
        if (!e.online || e.busy) continue;
        if (likeliest.empty() || e.id == app.Settings().lastPc) likeliest = e.id;
    }
    auto connect = [&](const PcEntry& e) {
        if (e.lan) app.ConnectLan(e.lanInfo);
        else app.ConnectCloud(e.cloudInfo);
    };
    // Auto connect happens once, when RinCast opens: never after you've disconnected yourself.
    static bool triedAutoConnect = false;
    if (!triedAutoConnect && app.Settings().autoConnect && app.ConnectionProblem().empty()) {
        for (const auto& e : entries) {
            if (e.id != app.Settings().lastPc || !e.online || e.busy) continue;
            triedAutoConnect = true;
            connect(e);
            return;
        }
    }
    // Someone's using a PC: connecting ends their session, so it takes a second press.
    std::string& takeOverId = g_takeOverId;
    float& takeOverAt = g_takeOverAt;
    const float rowStep = kPcRowH + 10;
    const float scrollH = std::max(0.f, list.h - 70);
    const float scroll = ui.BeginScroll("pcs", {list.x - 8, list.y, list.w + 16, scrollH}, entries.size() * rowStep);
    float y = list.y - scroll;
    for (const auto& e : entries) {
        const Rect card{list.x, y, list.w, kPcRowH};
        const std::string id = "pc-" + e.id;
        const bool armed = e.busy && takeOverId == e.id && ui.Time() - takeOverAt < 4.f;
        const std::string detail = e.busy ? Tr("pcDetail.busy") : e.detail;
        ui.NextLabel(e.name + ", " + detail);
        if (ui.Hit(id.c_str(), card, e.online)) {
            if (e.busy && !armed) {
                takeOverId = e.id;
                takeOverAt = ui.Time();
            } else {
                takeOverId.clear();
                takeOverAt = -100.f;
                connect(e);
            }
        }
        const bool hot = ui.IsHot(id.c_str());
        const bool held = ui.IsHeld(id.c_str());
        // While Tr("btn.tryAgain") is on show, that's the main action.
        const bool primary = e.online && !armed && e.id == likeliest && app.ConnectionProblem().empty();
        CardShadow(ui, card, kCardRadius, 10.f);
        R.RectBorder(card, held ? kHover : kSurface, kCardRadius, (hot || held) ? kAccent : kBorderSubtle, (hot || held) ? 2.f : 1.5f);
        if (primary) R.RectFill({card.x + 10.f, card.y + 18.f, 4.f, card.h - 36.f}, kAccent, 2.f);
        // The transport speaks through the badge: cable, VPN, internet or LAN.
        const char* icon = e.lan ? (e.lanInfo.viaUsb ? "link" : e.lanInfo.viaVpn ? "vpn_lock" : "wifi") : e.online ? "cloud" : "cloud_off";
        R.RectFill({card.x + 26, card.y + 24, 56, 56}, kSurfaceElevated, 28.f);
        R.Icon(icon, card.x + 54, card.y + 52, 28, e.online ? kAccent : kFaint);
        // Readiness on the badge's shoulder: green ready, amber busy, grey offline.
        R.Circle(card.x + 74, card.y + 72, 9, kSurface);
        R.Circle(card.x + 74, card.y + 72, 6, !e.online ? kFaint : e.busy ? kWarn : kGood);
        const float actionW = armed ? 232.f : 176.f;
        const float textX = card.x + 100.f;
        const float textW = std::max(120.f, card.Right() - 20.f - actionW - 16.f - textX);
        R.TextIn(e.name, {textX, card.y + 18, textW, 36}, 26, e.online ? kText : kMuted, Face::SemiBold);
        R.TextIn(detail, {textX, card.y + 56, textW, 30}, 21, e.busy ? kWarn : kMuted, Face::Medium);
        // Looks like a button; the whole card takes the click, which is easier to hit.
        const Rect action{card.Right() - 20.f - actionW, card.y + (kPcRowH - 54.f) * 0.5f, actionW, 54.f};
        if (e.online) {
            if (armed) {
                R.RectFill(action, kDangerFill, kRadius);
                ArmBar(ui, action, takeOverAt);
            } else if (primary) {
                R.RectFill(action, hot ? kAccentHover : kAccent, kRadius);
            } else {
                R.RectBorder(action, hot ? kControlHover : kControl, kRadius, kBorderSubtle, 1.5f);
            }
            R.TextIn(armed ? Tr("btn.pressTakeOver") : e.busy ? Tr("btn.takeOver") : Tr("btn.connect"), action, 21, armed ? kOnDanger : primary ? kOnAccent : kText, Face::SemiBold, Align::Center);
        } else {
            R.TextIn(Tr("pcDetail.offline"), action, 21, kMuted, Face::SemiBold, Align::Right);
        }
        y += rowStep;
    }
    ui.EndScroll();
    // A network that blocks discovery can hide the one you're after.
    ButtonRow more{list.x, list.Bottom() - 54};
    if (more.Add(ui, "manual", Tr("btn.enterAddress"))) openAddress();
}

// Advances by one UTF-8 codepoint without splitting multi-byte sequences.
size_t NextUtf8Boundary(const std::string& s, size_t pos) {
    if (pos >= s.size()) return s.size();
    size_t next = pos + 1;
    while (next < s.size() && (static_cast<unsigned char>(s[next]) & 0xC0u) == 0x80u) next++;
    return next;
}

// Up to two lines, then an ellipsis. Prefers word breaks on spaces, and falls back to
// UTF-8 character boundaries so space-less CJK titles wrap onto the second line cleanly.
void TwoLines(Ui& ui, const std::string& text, const Rect& r, float size, float lineHeight) {
    if (r.w <= 0.f || text.empty()) return;
    UiRenderer& R = ui.R();
    if (R.Measure(text, size, Face::SemiBold) <= r.w) {
        R.Text(text, r.x, r.y, size, kText, Face::SemiBold);
        return;
    }
    size_t cut = 0;
    for (size_t i = text.find(' '); i != std::string::npos; i = text.find(' ', i + 1)) {
        if (R.Measure(text.substr(0, i), size, Face::SemiBold) > r.w) break;
        cut = i;
    }
    if (cut > 0) {
        R.Text(text.substr(0, cut), r.x, r.y, size, kText, Face::SemiBold);
        size_t rest = cut + 1;
        while (rest < text.size() && text[rest] == ' ') rest++;
        if (rest < text.size())
            R.Text(R.Ellipsize(text.substr(rest), r.w, size, Face::SemiBold), r.x, r.y + lineHeight, size, kText, Face::SemiBold);
        return;
    }
    size_t pos = 0;
    while (pos < text.size()) {
        const size_t next = NextUtf8Boundary(text, pos);
        if (R.Measure(text.substr(0, next), size, Face::SemiBold) > r.w) break;
        pos = next;
    }
    if (pos == 0) {
        R.Text(R.Ellipsize(text, r.w, size, Face::SemiBold), r.x, r.y, size, kText, Face::SemiBold);
        return;
    }
    R.Text(text.substr(0, pos), r.x, r.y, size, kText, Face::SemiBold);
    size_t rest = pos;
    while (rest < text.size() && text[rest] == ' ') rest++;
    if (rest < text.size())
        R.Text(R.Ellipsize(text.substr(rest), r.w, size, Face::SemiBold), r.x, r.y + lineHeight, size, kText, Face::SemiBold);
}

void PageGames(Ui& ui, const Rect& body) {
    App& app = *g_app;
    UiRenderer& R = ui.R();
    if (!Connected(app)) {
        const StatusBox sb = StatusCard(ui, body, "sports_esports", Tr("games.connectFirst"), Tr("games.connectFirstHint"), 54.f);
        ButtonRow b{sb.x, sb.y};
        if (b.Add(ui, "to-computers", Tr("btn.choosePc"), ButtonStyle::Primary)) ShowPage(app, kComputers);
        return;
    }
    auto& games = app.Games();
    if (games.empty() && !app.GamesAnswered() && app.GamesRequestedAgo() >= 5.f) {
        const StatusBox sb = StatusCard(ui, body, "error", Tr("games.noAnswer"), Tr("games.noAnswerHint"), 54.f, kWarn);
        ButtonRow b{sb.x, sb.y};
        if (b.Add(ui, "refresh", Tr("btn.tryAgain"), ButtonStyle::Primary, true, "refresh")) app.RequestGames();
        return;
    }
    if (games.empty() && !app.GamesAnswered()) {
        StatusCard(ui, body, "search", Tr("games.looking"), {}, 0.f, kText, true);
        return;
    }
    if (games.empty()) {
        const StatusBox sb = StatusCard(ui, body, "sports_esports", Tr("games.none"), Tr("games.noneHint"), 54.f);
        ButtonRow b{sb.x, sb.y};
        if (b.Add(ui, "refresh", Tr("btn.lookAgain"), ButtonStyle::Primary, true, "refresh")) app.RequestGames();
        return;
    }
    const float refreshW = std::max(120.f, ButtonWidth(ui, Tr("btn.lookAgain")) + 36.f);
    if (ui.Button("games-refresh", {body.Right() - refreshW, body.y, refreshW, 44.f}, Tr("btn.lookAgain"), "refresh"))
        app.RequestGames();
    const Rect grid{body.x, body.y + 56.f, body.w, std::max(80.f, body.h - 56.f)};
    const int cols = 4;
    const float gap = 16;
    const float cardW = (grid.w - gap * (cols - 1)) / cols;
    const float cardH = cardW * 1.5f + 72;
    const int rows = int((games.size() + cols - 1) / cols);
    const float scroll = ui.BeginScroll("games", ScrollViewport(grid), rows * (cardH + gap));
    for (size_t i = 0; i < games.size(); i++) {
        GameInfo& g = games[i];
        const Rect card{grid.x + (i % cols) * (cardW + gap), grid.y + (i / cols) * (cardH + gap) - scroll, cardW, cardH};
        if (card.Bottom() < grid.y || card.y > grid.Bottom()) continue;
        app.RequestGameImage(g);
        const std::string id = "game-" + g.id;
        const Rect art{card.x, card.y, cardW, cardW * 1.5f};
        ui.NextLabel(g.name);
        if (ui.Hit(id.c_str(), card)) app.LaunchGame(g.id);
        const bool hot = ui.IsHot(id.c_str());
        const bool held = ui.IsHeld(id.c_str());
        CardShadow(ui, art, kCardRadius, hot ? 14.f : 10.f);
        if (g.image.id) {
            R.Image(g.image.id, art, kCardRadius);
            if (hot && !held) ui.HoverLighten(art, 1.f);
            R.RectBorder(art, Color(0, 0, 0, 0), kCardRadius, (hot || held) ? kAccent : kBorderSubtle, (hot || held) ? 2.5f : 1.5f);
        } else {
            R.RectBorder(art, held ? kHover : kSurface, kCardRadius, (hot || held) ? kAccent : kBorderSubtle, (hot || held) ? 2.5f : 1.5f);
            R.Icon("sports_esports", art.x + art.w / 2, art.y + art.h / 2, 56, kFaint);
        }
        if (held) R.RectFill(art, Color(0, 0, 0, 0.35f), kCardRadius);
        if (hot) {
            // The card under the ray offers play in its top corner.
            R.Circle(art.Right() - 26, art.y + 26, 20.5f, kSurface.WithAlpha(0.90f));
            R.Circle(art.Right() - 26, art.y + 26, 18.f, kAccent);
            R.Icon("play_arrow", art.Right() - 26, art.y + 26, 22, kOnAccent);
        }
        if (app.VrRunning() && app.VrStateText() == g.name) {
            const std::string runningText = Tr("games.running");
            const float tagW = std::clamp(R.Measure(runningText, 20, Face::SemiBold) + 38.f, 84.f, std::max(84.f, art.w - 16.f));
            const Rect tag{art.x + 8, art.y + 8, tagW, 34};
            R.RectBorder(tag, kAccentSubtle, 17.f, kAccent, 1.5f);
            R.Circle(tag.x + 16, tag.y + 17, 4.5f, kGood);
            R.TextIn(runningText, {tag.x + 26, tag.y, std::max(20.f, tag.w - 30), tag.h}, 20, kText, Face::SemiBold);
        }
        TwoLines(ui, g.name, {card.x, art.Bottom() + 8, cardW, 60}, 20, 26);
    }
    ui.EndScroll();
}

bool PageVrQuality(Ui& ui, const Rect& body) {
    App& app = *g_app;
    HeadsetSettings& s = app.Settings();
    bool changed = false;
    const float gap = 24, w = (body.w - gap) / 2;
    // This page grew with the quality-profile and enhancement rows and no longer
    // fits on one screen - the lower controls were unreachable with the remote.
    // Same stick-only scroll as the General page (the trigger pull cancels a drag).
    static float contentBottom = 0;
    const float scroll = ui.BeginScroll("vr-quality", ScrollViewport(body), std::max(0.f, contentBottom - body.y), false);
    Column l{body.x, body.y - scroll, w};
    // A86 (user, 2026-11-23): the "responsive <-> sharp" slider that used to sit at the
    // top of this page is GONE from both ends of the product. It had already stopped
    // being a choice in A84 (the PC read it as the floor the tuner worked above), and
    // the user's call was to stop asking at all: "the tuner handles it". The picture
    // tier is now session state on the PC, the headset neither shows nor sends it, and
    // streamProfile is no longer a synced key either way (pc/streamer/src/settings.cpp
    // stopped persisting it). Nothing replaced the row - there is no control here any
    // more, only the image controls below it.
    OpeningCard(ui, l, "vr-image", Tr("vr.imageSection"), "high_quality");
    // Pixels per eye, against the headset's panel. Each change restarts the stream (and may ask
    // for a SteamVR restart), so it's applied when the handle is let go.
    float& dragScale = g_dragVrScale;
    float& dragBitrate = g_dragVrBitrate;
    float& dragFoveaSize = g_dragVrFoveaSize;
    float& dragFoveaPeriph = g_dragVrFoveaPeriph;
    static float lastVrPageSec = -1.f;
    const float nowSec = ui.Time();
    if (lastVrPageSec >= 0.f && (nowSec - lastVrPageSec) > 0.5f) {
        FlushVrQualitySettings(app);
    }
    lastVrPageSec = nowSec;

    if (CheckRow(ui, l, "match-steamvr", Tr("vr.matchSteamVr"), s.matchSteamVr, Tr("vr.matchSteamVrHint"))) {
        if (s.matchSteamVr) dragScale = -1.f;
        changed = true;
        if (app.VrRunning()) app.PostNotice(Tr("notice.restartSteamVrForRes"));
    }
    float scale = std::clamp(dragScale >= 0 ? dragScale : s.vrScale, kMinVrScale, kMaxVrScale);
    uint32_t fullW = 0, fullH = 0;
    app.Device().FullResolution(app.Xr(), fullW, fullH);
    auto align32 = [](uint32_t v) { return std::max(32u, (v + 16u) / 32u * 32u); };
    const uint32_t dispW = fullW > 0 ? align32(uint32_t(std::round(float(fullW) * scale))) : 0;
    const uint32_t dispH = fullH > 0 ? align32(uint32_t(std::round(float(fullH) * scale))) : 0;
    const std::string pixels = PixelSize(int(dispW), int(dispH));
    if (BarRow(ui, l, "resolution", Tr("vr.resolution"), scale, kMinVrScale, kMaxVrScale, 0.05f,
               s.matchSteamVr ? std::string(Tr("vr.sameAsSteamVr")) : Percent(scale) + ", " + pixels, !s.matchSteamVr, 1.f))
        dragScale = std::clamp(scale, kMinVrScale, kMaxVrScale);
    if (dragScale >= 0 && !ui.IsHeld("resolution")) {
        const float clampedScale = std::clamp(dragScale, kMinVrScale, kMaxVrScale);
        const bool resChanged = std::fabs(s.vrScale - clampedScale) > 0.001f;
        s.SetVrScale(clampedScale);
        dragScale = -1.f;
        changed = true;
        if (resChanged && app.VrRunning()) app.PostNotice(Tr("notice.restartSteamVrForRes"));
    }
    l.y += 10;
    Label(ui, l, Tr("vr.fpsLabel"));
    std::vector<std::string> rates;
    int ri = 0;
    const auto available = app.Xr().RefreshRates();
    for (size_t i = 0; i < available.size(); i++) {
        rates.push_back(std::to_string(int(std::round(available[i]))));
        if (std::fabs(available[i] - s.refreshRate) < 1) ri = int(i);
    }
    if (rates.size() > 1) {
        if (RadioLine(ui, l, "rate", Tr("vr.fpsA11y"), rates, ri) && ri >= 0 && size_t(ri) < available.size()) {
            s.refreshRate = available[size_t(ri)];
            changed = true;
        }
    } else if (!rates.empty()) {
        ui.R().Text(rates[0] + " fps", l.x, l.y + 6, 21, kText);
        l.bottom = std::max(l.bottom, l.y + 27.f);
        l.y += 46;
    }
    // A97: the app already reports this device's decode wall to the PC (media/video_decoder.cpp:100),
    // the PC turns it into a WARN at stream start, and none of it ever came back to the page that
    // picks the pixels - so "it stutters, why" had no answer on screen. Same figure, same condition as
    // the PC's (client_session.cpp:1458 checks the rate against the hint and nothing else), shown
    // where the choice is made. It is a known value for one model, not a live measurement, so the
    // wording says "known" and the line is advice, never a lock: the slider still goes where it wants.
    // `ask` is the rate the stream really gets: with one entry in the list the PC clamps to it.
    // ROUND32 H3: no longer `static const` - that froze the figure for the life of the process, and
    // this page is painted every frame, so a per-frame probe was out of the question too.
    // CachedCapabilities() is the middle ground: the table + MediaCodecList are re-read at most
    // every kCapsRefreshMinNs, so a caps change reaches this line instead of never reaching it.
    const int wallFps = VideoDecoder::CachedCapabilities().maxFpsAtMaxRes;
    const float ask = (rates.empty() || ri < 0 || size_t(ri) >= available.size()) ? s.refreshRate : available[size_t(ri)];
    if (wallFps > 0 && ask > float(wallFps)) {
        std::string wall = Trf("vr.decodeWall", {{"fps", std::to_string(wallFps)}});
        if (!s.frameGeneration) wall += Tr("vr.decodeWallAction");
        Callout(ui, l, wall, kWarn, kWarnBg, "warning");
    }
    changed |= CheckRow(ui, l, "framegen", Tr("vr.frameGen"), s.frameGeneration, Tr("vr.frameGenHint"));
    l.y += 10;
    Label(ui, l, Tr("vr.codecLabel"));
    // Not static: a static initializer would freeze the translated label in whatever
    // language was active the first time this page opened.
    const std::vector<std::string> codecs = {Tr("codec.auto"), "HEVC", "AV1", "H.264"};
    static const char* ck[] = {"auto", "hevc", "av1", "h264"};
    int ci = 0;
    for (int i = 0; i < 4; i++)
        if (s.codec == ck[i]) ci = i;
    if (RadioGrid(ui, l, "codec", Tr("vr.codecLabel"), codecs, ci, 2) && ci >= 0 && ci < 4) {
        s.codec = ck[ci];
        changed = true;
    }
    changed |= CheckRow(ui, l, "10bit", Tr("vr.tenBit"), s.tenBit, ci == 3 ? Tr("vr.needsHevcAv1") : "", ci != 3);
    ClosingCard(ui, l);
    OpeningCard(ui, l, "vr-enhance", Tr("vr.enhancements"), "auto_awesome");
    changed |= CheckRow(ui, l, "upscaling", Tr("vr.upscaling"), s.upscaling, Tr("vr.upscalingHint"));
    if (!s.matchSteamVr && scale >= 1.0f - 0.001f && s.upscaling) Callout(ui, l, Tr("vr.upscaleRedundantWarn"), kWarn, kWarnBg, "warning");
    float sharpenPct = std::clamp(std::round(s.vrSharpen * 100.0f), 0.0f, 100.0f);
    const std::string sharpenText = sharpenPct <= 0.5f ? Tr("stat.frameGen.off") : std::to_string(int(sharpenPct)) + "%";
    const float sharpenMark = s.upscaling ? 20.f : 30.f;
    if (BarRow(ui, l, "vr-sharpen", Tr("vr.sharpen"), sharpenPct, 0, 100, 5, sharpenText, true, sharpenMark)) {
        s.vrSharpen = std::clamp(sharpenPct / 100.0f, 0.0f, 1.0f);
        g_vrQualityDirty = true;
    }
    if (s.upscaling && s.vrSharpen > 0.30f) Callout(ui, l, Tr("vr.sharpenOverlapWarn"), kWarn, kWarnBg, "warning");
    float vibrancePct = std::clamp(std::round((s.vrVibrance / rc::bounds::kVibranceMax) * 100.0f), 0.0f, 100.0f);
    const std::string vibranceText = vibrancePct <= 0.5f ? Tr("stat.frameGen.off") : std::to_string(int(vibrancePct)) + "%";
    if (BarRow(ui, l, "vr-vibrance", Tr("vr.vibrance"), vibrancePct, 0, 100, 5, vibranceText)) {
        s.vrVibrance = std::clamp((vibrancePct / 100.0f) * rc::bounds::kVibranceMax, 0.0f, rc::bounds::kVibranceMax);
        g_vrQualityDirty = true;
    }
    float darkPct = std::clamp(std::round((s.vrDarkGamma / rc::bounds::kDarkGammaMax) * 100.0f), 0.0f, 100.0f);
    const std::string darkText = darkPct <= 0.5f ? Tr("stat.frameGen.off") : std::to_string(int(darkPct)) + "%";
    if (BarRow(ui, l, "vr-dark-gamma", Tr("vr.darkGamma"), darkPct, 0, 100, 5, darkText)) {
        s.vrDarkGamma = std::clamp((darkPct / 100.0f) * rc::bounds::kDarkGammaMax, 0.0f, rc::bounds::kDarkGammaMax);
        g_vrQualityDirty = true;
    }
    if (g_vrQualityDirty && !ui.IsHeld("vr-sharpen") && !ui.IsHeld("vr-vibrance") && !ui.IsHeld("vr-dark-gamma")) {
        g_vrQualityDirty = false;
        app.SaveSettings();
    }
    if (s.vrDarkGamma > 0.05f && (!s.tenBit || s.codec == "h264")) Callout(ui, l, Tr("vr.darkBandingWarn"), kWarn, kWarnBg, "warning");
    ClosingCard(ui, l);

    Column c{body.x + w + gap, body.y - scroll, w};
    OpeningCard(ui, c, "vr-bitrate", Tr("vr.bitrateSection"), "speed");
    // The PC tells what its own limit is once connected.
    const int pcLimit = JsonInt(app.ServerInfo(), "vrBitrateMbps", 0);
    bool followPc = s.vrBitrateMbps == 0;
    if (CheckRow(ui, c, "bitrate-pc", Tr("vr.usePcLimit"), followPc)) {
        const int fallbackMbps = pcLimit > 0 ? pcLimit : 150;
        s.vrBitrateMbps = followPc ? 0 : std::clamp(fallbackMbps, rc::bounds::kVrBitrateMin, rc::bounds::kVrBitrateMax);
        dragBitrate = -1.f;
        changed = true;
    }
    const bool usePc = s.vrBitrateMbps == 0;
    const int displayMbps = usePc ? (pcLimit > 0 ? pcLimit : 150) : s.vrBitrateMbps;
    float bitrate = float(std::clamp(dragBitrate >= 0.f ? int(std::round(dragBitrate)) : displayMbps,
                                     rc::bounds::kVrBitrateMin, rc::bounds::kVrBitrateMax));
    const std::string bitrateText = !usePc ? std::to_string(int(std::round(bitrate))) + " Mbps"
                                           : pcLimit > 0 ? std::to_string(pcLimit) + " Mbps" : Tr("vr.setOnPc");
    if (BarRow(ui, c, "bitrate", Tr("vr.bitrateLabel"), bitrate, float(rc::bounds::kVrBitrateMin),
               float(rc::bounds::kVrBitrateMax), 10, bitrateText, !usePc)) {
        dragBitrate = std::clamp(bitrate, float(rc::bounds::kVrBitrateMin), float(rc::bounds::kVrBitrateMax));
    }
    if (dragBitrate >= 0.f && !ui.IsHeld("bitrate")) {
        const int nextMbps = std::clamp(int(std::round(dragBitrate)), rc::bounds::kVrBitrateMin, rc::bounds::kVrBitrateMax);
        if (s.vrBitrateMbps != nextMbps) {
            s.vrBitrateMbps = nextMbps;
            changed = true;
        }
        dragBitrate = -1.f;
    }
    changed |= CheckRow(ui, c, "adaptive", Tr("vr.adaptive"), s.adaptiveBitrate);
    ClosingCard(ui, c);
    OpeningCard(ui, c, "vr-fovea", Tr("vr.foveationSection"), "center_focus_strong");
    const bool externalEyeTracking = JsonBool(app.ServerInfo(), "externalEyeTracking", false);
    std::string foveaHint = Tr(app.GazeSupported() ? "vr.foveatedHint" : "vr.foveatedFixedHint");
    if (externalEyeTracking && !s.gazeFoveation) foveaHint += Tr("vr.foveatedExternalPc");
    changed |= CheckRow(ui, c, "foveated", Tr("vr.foveated"), s.gazeFoveation, foveaHint);
    const bool foveaControlsActive = s.gazeFoveation || externalEyeTracking;
    changed |= CheckRow(ui, c, "foveadebug", Tr("vr.foveaDebug"), s.foveaDebug,
                        Tr("vr.foveaDebugHint"), foveaControlsActive);
    float foveaSizeVal = dragFoveaSize >= 0.f ? std::clamp(dragFoveaSize, 0.15f, 0.80f)
                                              : (s.foveaSize > 0.01f ? std::clamp(s.foveaSize, 0.15f, 0.80f) : 0.15f);
    const std::string foveaSizeText = foveaSizeVal <= 0.16f ? std::string(Tr("codec.auto")) : Percent(foveaSizeVal);
    if (BarRow(ui, c, "vr-fovea-size", Tr("vr.foveaSize"), foveaSizeVal, 0.15f, 0.80f, 0.05f, foveaSizeText, foveaControlsActive))
        dragFoveaSize = std::clamp(foveaSizeVal, 0.15f, 0.80f);
    if (dragFoveaSize >= 0.f && !ui.IsHeld("vr-fovea-size")) {
        const float nextVal = dragFoveaSize <= 0.16f ? 0.0f : std::clamp(std::round(dragFoveaSize * 20.f) / 20.f, 0.20f, 0.80f);
        if (std::fabs(s.foveaSize - nextVal) > 0.001f) {
            s.foveaSize = nextVal;
            changed = true;
        }
        dragFoveaSize = -1.f;
    }
    float foveaPeriphVal = dragFoveaPeriph >= 0.f ? std::clamp(dragFoveaPeriph, 0.20f, 0.80f)
                                                  : (s.foveaPeriphery > 0.01f ? std::clamp(s.foveaPeriphery, 0.20f, 0.80f) : 0.20f);
    const std::string foveaPeriphText = foveaPeriphVal <= 0.21f ? std::string(Tr("codec.auto")) : Percent(foveaPeriphVal);
    if (BarRow(ui, c, "vr-fovea-periph", Tr("vr.foveaPeriphery"), foveaPeriphVal, 0.20f, 0.80f, 0.05f, foveaPeriphText, foveaControlsActive))
        dragFoveaPeriph = std::clamp(foveaPeriphVal, 0.20f, 0.80f);
    if (dragFoveaPeriph >= 0.f && !ui.IsHeld("vr-fovea-periph")) {
        const float nextVal = dragFoveaPeriph <= 0.21f ? 0.0f : std::clamp(std::round(dragFoveaPeriph * 20.f) / 20.f, 0.25f, 0.80f);
        if (std::fabs(s.foveaPeriphery - nextVal) > 0.001f) {
            s.foveaPeriphery = nextVal;
            changed = true;
        }
        dragFoveaPeriph = -1.f;
    }
    ClosingCard(ui, c);
    OpeningCard(ui, c, "vr-tracking", Tr("vr.tracking"), "view_in_ar");
    // The Quest can't run body and finger tracking together, so there each turns the other off.
    Headset& device = app.Device();
    const bool exclusive = device.BodyExcludesFingers();
    if (device.BodySupported(app.Xr())) {
        const std::string status = device.BodyStatus();
        const char* hint = device.BodyHint();
        if (CheckRow(ui, c, "body", Tr("vr.bodyTracking"), s.bodyTracking, !status.empty() ? status : hint ? hint : "")) {
            changed = true;
            if (s.bodyTracking && exclusive) s.fingersWithControllers = false;
        }
        if (const char* action = device.BodyAction()) {
            ButtonRow b{c.x + 44, c.y};
            b.maxRight = c.x + c.w;
            if (b.Add(ui, "body-action", action)) device.RunBodyAction(app.Xr());
            c.bottom = std::max(c.bottom, c.y + 54.f);
            c.y += 62;
        }
    }
    if (app.Input().SimultaneousSupported() &&
        CheckRow(ui, c, "fingers", Tr("vr.fingerTracking"), s.fingersWithControllers, exclusive ? Tr("vr.fingerExclusive") : "")) {
        changed = true;
        if (s.fingersWithControllers && exclusive) {
            s.bodyTracking = false;
            s.passthroughArms = false;
        }
    }
    changed |= CheckRow(ui, c, "handsgames", Tr("vr.handsInGames"), s.handsInGames);
    if (device.FaceSupported(app.Xr())) {
        const char* faceHint = device.FaceHint();
        changed |= CheckRow(ui, c, "face", Tr("vr.faceTracking"), s.faceTracking, faceHint ? faceHint : "");
    }
    ClosingCard(ui, c);
    // Hand the measured content height to the next frame for the scroll range.
    contentBottom = std::max(l.y, c.y) + scroll;
    ui.EndScroll();
    return changed;
}

// The keyboard's settings (BetterFrame Keyboard's, from Steam's Settings > Keyboard on the Frame).
// They apply straight away and are kept with the keyboard's own.
// Returns true if the headset-level PC keyboard mode toggle changed.
bool KeyboardSettings(Ui& ui, Column& l, Column& c) {
    App& app = *g_app;
    HeadsetSettings& s = app.Settings();
    kb::Keyboard& kbd = app.Kb();
    kb::Config& k = kbd.Conf();
    const kb::Data& data = kb::Data::Get();
    bool changed = false;
    OpeningCard(ui, l, "kbd-keys", Tr("kbd.section"), "keyboard");
    const bool pcKbChanged = CheckRow(ui, l, "use-pc-keyboard", Tr("desktop.usePcKeyboard"), s.usePcKeyboard);
    if (!s.usePcKeyboard) {
        l.y += 8;
        Label(ui, l, Tr("kbd.theme"));
        const auto& themes = kb::Keyboard::ThemeNames();
        std::vector<std::string> themeNames;
        int theme = 0;
        for (size_t i = 0; i < themes.size(); i++) {
            themeNames.push_back(Tr(("kbd.theme." + themes[i]).c_str()));
            if (themes[i] == k.theme) theme = int(i);
        }
        if (!themes.empty() && RadioGrid(ui, l, "kbtheme", Tr("kbd.theme"), themeNames, theme, 2) &&
            theme >= 0 && size_t(theme) < themes.size()) {
            k.theme = themes[size_t(theme)];
            changed = true;
        }
        l.y += 8;
        float backdrop = std::clamp(k.backdrop / 100.f, 0.f, 1.f);
        if (BarRow(ui, l, "kbbackdrop", Tr("kbd.backdrop"), backdrop, 0, 1, 0.1f, Percent(backdrop))) {
            k.backdrop = std::clamp(int(std::round(backdrop * 100.f)), 0, 100);
            app.Settings().keyboard.backdrop = k.backdrop;
            g_desktopSaveDirty = true;
        }
        l.y += 8;
        Label(ui, l, Tr("kbd.bar"));
        static const char* bars[] = {"top", "bottom", "off"};
        int bar = k.bar == "bottom" ? 1 : k.bar == "off" ? 2 : 0;
        if (RadioLine(ui, l, "kbbar", Tr("kbd.bar"), {Tr("kbd.barTop"), Tr("kbd.barBottom"), Tr("kbd.off")}, bar) &&
            bar >= 0 && bar < 3) {
            k.bar = bars[bar];
            changed = true;
        }
        Label(ui, l, Tr("kbd.bottom"));
        int bottom = k.bottom == "laptop" ? 1 : 0;
        if (RadioLine(ui, l, "kbbottom", Tr("kbd.bottom"), {".?123, Fn, Ctrl", Tr("kbd.bottomLaptop")}, bottom)) {
            k.bottom = bottom ? "laptop" : "default";
            changed = true;
        }
        changed |= CheckRow(ui, l, "kbtips", Tr("kbd.tips"), k.tips, Tr("kbd.tipsHint"));
        ButtonRow rb{l.x, l.y};
        if (rb.Add(ui, "kbreset", Tr("kbd.reset"))) kbd.ResetPlace();
        l.bottom = std::max(l.bottom, l.y + 54.f);
        l.y += 64;
    }
    ClosingCard(ui, l);
    if (!s.usePcKeyboard) {
        OpeningCard(ui, c, "kbd-typing", Tr("kbd.typingSection"), "language");
        // The current value sits in a raised row with its Change button, so the pair reads as one control.
        auto picker = [&](const char* id, const char* label, const std::string& value, const char* page) {
            Label(ui, c, Tr(label));
            const Rect row{c.x, c.y, c.w, 54};
            ui.R().RectBorder(row, kSurfaceElevated, kRadius, kBorderSubtle, 1.5f);
            const float bw = std::min(row.w - 20.f, ButtonWidth(ui, Tr("kbd.change")));
            ui.R().TextIn(value, {row.x + 16, row.y, std::max(60.f, row.w - bw - 32.f), row.h}, 22, kText, Face::SemiBold);
            ui.NextLabel(std::string(Tr(label)) + ", " + value);
            if (ui.Button(id, {row.Right() - 5.f - bw, row.y + 5.f, bw, row.h - 10.f}, Tr("kbd.change"))) {
                app.ToggleWindow("keyboard", true);
                kbd.OpenPicker(page);
            }
            c.bottom = std::max(c.bottom, c.y + 54.f);
            c.y += 66;
        };
        const kb::Lang& lang = data.Language(k.lang);
        picker("kblang", "kbd.language", lang.name, "lang");
        picker("kbfmt", "kbd.layout", k.fmt == "default" || !lang.reformat ? lang.native : data.FormatName(k.fmt), "fmt");
        changed |= CheckRow(ui, c, "kbwords", Tr("kbd.words"), k.words);
        changed |= CheckRow(ui, c, "kbpreview", Tr("kbd.preview"), k.preview);
        c.y += 8;
        Label(ui, c, Tr("kbd.hold"));
        int hold = k.hold == "shift" ? 1 : 0;
        if (RadioLine(ui, c, "kbhold", Tr("kbd.hold"), {Tr("kbd.holdRepeat"), Tr("kbd.holdShift")}, hold)) {
            k.hold = hold ? "shift" : "repeat";
            changed = true;
        }
        Label(ui, c, Tr("kbd.sound"));
        static const char* sounds[] = {"deep", "light", "off"};
        int sound = k.sound == "light" ? 1 : k.sound == "off" ? 2 : 0;
        if (RadioLine(ui, c, "kbsound", Tr("kbd.sound"), {Tr("kbd.soundDeep"), Tr("kbd.soundLight"), Tr("kbd.off")}, sound) &&
            sound >= 0 && sound < 3) {
            k.sound = sounds[sound];
            changed = true;
        }
        ClosingCard(ui, c);
        if (changed) {
            kbd.ConfChanged();
            app.Settings().keyboard = k;
            g_desktopSaveDirty = false;
            app.SaveSettings();
        }
    }
    return pcKbChanged;
}

bool PageDesktop(Ui& ui, const Rect& body) {
    App& app = *g_app;
    HeadsetSettings& s = app.Settings();
    bool changed = false;
    bool shapeChanged = false;
    bool resetRelayout = false;
    const float gap = 24, w = (body.w - gap) / 2;
    const float distanceBefore = s.screenDistance;
    // The keyboard's settings made the page longer than it is: it scrolls, with the stick (see PageGeneral).
    static float contentBottom = 0;
    const float scroll = ui.BeginScroll("desktop", ScrollViewport(body), std::max(0.f, contentBottom - body.y), false);
    Column l{body.x, body.y - scroll, w};
    OpeningCard(ui, l, "desktop-screens", Tr("desktop.screensSection"), "desktop_windows");
    float curve = std::clamp(s.curvature, 0.f, 1.f);
    if (BarRow(ui, l, "curve", Tr("desktop.curve"), curve, 0, 1, 0.05f, curve < 0.03f ? Tr("desktop.flat") : Percent(curve))) {
        s.curvature = std::clamp(curve, 0.f, 1.f);
        shapeChanged = true;
        g_desktopSaveDirty = true;
    }
    l.y += 8;
    float dist = std::clamp(s.screenDistance, 0.5f, 15.f);
    char hint[32];
    snprintf(hint, sizeof(hint), "%.2f m", dist);
    if (BarRow(ui, l, "distance", Tr("desktop.distance"), dist, 0.5f, 15.f, 0.05f, hint)) {
        s.screenDistance = std::clamp(dist, 0.5f, 15.f);
        shapeChanged = true;
        g_desktopSaveDirty = true;
    }
    l.y += 8;
    ButtonRow b{l.x, l.y};
    if (b.Add(ui, "arrange", Tr("btn.recenter"), ButtonStyle::Secondary, true, "center_focus_strong")) app.Recenter();
    // Reset the saved screen arrangement to the defaults: App::ResetDesktopLayout() empties the
    // per-screen desktopLayouts, restores the three global placement values to their settings.h
    // defaults, relayouts the monitors on the default arc (which levels any remembered tilt) and
    // pulls the panels back in front of the monitors. The saved bounds are untouched.
    // Do NOT call UpdateScreenShape here: it scales existing poses/widths by distScale and, when a
    // stream is up, recaptures desktopLayouts from the current windows - which would refill the
    // memory we just cleared and double-scale the width. The generic tail reshape below is skipped
    // for this frame (resetRelayout).
    if (b.Add(ui, "reset-layout", Tr("desktop.resetLayout"), ButtonStyle::Secondary, true, "refresh")) {
        app.ResetDesktopLayout();
        changed = true;       // persisted by the outer `if (changed) ApplyStreamSettings()` save below
        resetRelayout = true;
    }
    l.bottom = std::max(l.bottom, l.y + 54.f);
    l.y += 64;
    ClosingCard(ui, l);

    Column c{body.x + w + gap, body.y - scroll, w};
    OpeningCard(ui, c, "desktop-quality", Tr("desktop.qualitySection"), "tune");
    Label(ui, c, Tr("desktop.fpsLabel"));
    int fpsI = s.desktopFps == 0 ? 0 : s.desktopFps <= 30 ? 1 : s.desktopFps <= 60 ? 2 : 3;
    const std::vector<std::string> fps = {Tr("fps.auto"), "30", "60", "90"};
    if (RadioGrid(ui, c, "dfps", Tr("vr.fpsA11y"), fps, fpsI, 2) && fpsI >= 0 && fpsI < 4) {
        static const int v[] = {0, 30, 60, 90};
        s.desktopFps = v[fpsI];
        changed = true;
    }
#ifndef RINCAST_PICO_LEGACY
    c.y += 8;
    changed |= CheckRow(ui, c, "sharp", Tr("desktop.sharpText"), s.sharpLayers, Tr("desktop.sharpHint"));
#endif
    c.y += 8;
    changed |= CheckRow(ui, c, "desktop-input", Tr("desktop.input"), s.desktopInput, Tr("desktop.inputHint"));
    ClosingCard(ui, c);

    changed |= KeyboardSettings(ui, l, c);
    contentBottom = std::max(l.y, c.y) + scroll;
    ui.EndScroll();
    if ((shapeChanged || changed) && !resetRelayout) app.UpdateScreenShape(distanceBefore);
    if (changed) {
        // UX P2-15: a deferred desktop save is honoured on this path too. On the `changed` path the
        // BuildMainScreen caller runs `if (changed) app.ApplyStreamSettings()`, and ApplyStreamSettings
        // owns the SaveSettings() for this frame; writing the file again here was a duplicate save of
        // the same settings. The pending slider dirty flag is cleared without a local write, so the
        // caller's single save persists both the checkbox/radio change and the deferred slider state,
        // including m_settings.desktopLayouts. The non-`changed` deferral below still saves here, off
        // the hot path: while a slider is held `changed` is false and the deferral still applies.
        g_desktopSaveDirty = false;
    } else if (g_desktopSaveDirty && !ui.IsHeld("curve") && !ui.IsHeld("distance") && !ui.IsHeld("kbbackdrop")) {
        g_desktopSaveDirty = false;
        app.SaveSettings();
    }
    return changed;
}

bool PageEnvironment(Ui& ui, const Rect& body) {
    App& app = *g_app;
    HeadsetSettings& s = app.Settings();
    UiRenderer& R = ui.R();
    bool changed = false;
    static float contentBottom = 0;
    const float scroll = ui.BeginScroll("environment", ScrollViewport(body), std::max(0.f, contentBottom - body.y), false);
    const auto& envs = Environments();
    const float gap = 16, cardW = (body.w - 2 * gap) / 3, cardH = 194;
    int shown = 0;
    float y = body.y - scroll;
    for (const EnvironmentInfo& e : envs) {
        if (e.id == Environment::Passthrough && !app.Xr().PassthroughSupported()) continue;
        const Rect card{body.x + (shown % 3) * (cardW + gap), body.y - scroll + (shown / 3) * (cardH + gap), cardW, cardH};
        y = card.Bottom();
        shown++;
        const std::string id = std::string("env-") + e.key;
        const bool sel = s.environment == e.key;
        const std::string envKey = std::string("env.") + e.key;
        const char* envLabel = Tr(envKey.c_str());
        ui.NextLabel(envLabel);
        if (ui.Hit(id.c_str(), card)) {
            s.environment = e.key;
            changed = true;
        }
        const bool hot = ui.IsHot(id.c_str());
        const bool held = ui.IsHeld(id.c_str());
        CardShadow(ui, card, kCardRadius, 12.f);
        R.RectBorder(card, held ? kHover : kSurface, kCardRadius, sel ? kAccent : (hot || held) ? kAccent : kBorderSubtle, sel ? 3.f : (hot || held) ? 2.f : 1.5f);
        const Rect pic{card.x + 8, card.y + 8, card.w - 16, 128};
        const Texture& thumb = app.EnvironmentThumbnail(e.key);
        if (thumb.id) {
            R.Image(thumb.id, pic, kRadius);
            R.RectBorder(pic, Color(0, 0, 0, 0), kRadius, kLine, 1.f);
        } else {
            // Your own room and the void have no picture: the tile shows what they are.
            R.RectFill(pic, kSurfaceElevated, kRadius);
            const char* glyph = e.id == Environment::Passthrough ? "visibility" : e.id == Environment::Void ? "dark_mode" : "panorama_photosphere";
            R.Icon(glyph, pic.x + pic.w * 0.5f, pic.y + pic.h * 0.5f, 48, kMuted);
        }
        if (sel) {
            R.Circle(pic.Right() - 22, pic.y + 22, 16, kAccent);
            R.Icon("check", pic.Right() - 22, pic.y + 22, 20, kOnAccent);
        }
        if (held) R.RectFill(pic, Color(0, 0, 0, 0.25f), kRadius);
        else ui.HoverLighten(pic, hot ? 1.f : 0.f);
        R.TextIn(envLabel, {card.x + 12, pic.Bottom() + 4, card.w - 24, 40}, 20, kText, sel ? Face::SemiBold : Face::Medium);
    }
    Column c{body.x, y + 16, body.w};
    OpeningCard(ui, c, "env-brightness", Tr("env.brightness"), "light_mode");
    float b = std::clamp(s.skyBrightness, 0.3f, 1.6f);
    ui.NextLabel(Tr("env.brightness"));
    if (BarRow(ui, c, "brightness", "", b, 0.3f, 1.6f, 0.05f, Percent(b), true, 1.f)) {
        s.skyBrightness = std::clamp(b, 0.3f, 1.6f);
        g_envSaveDirty = true;
    }
    ClosingCard(ui, c);
    contentBottom = c.y + scroll;
    ui.EndScroll();
    if (changed) {
        g_envSaveDirty = false;
    } else if (g_envSaveDirty && !ui.IsHeld("brightness")) {
        g_envSaveDirty = false;
        app.SaveSettings();
    }
    contentBottom = c.y + scroll;
    ui.EndScroll();
    return changed;
}

void DrawStickCard(Ui& ui, const Rect& card, const std::string& title, const HandInput& hand, float deadzone,
                   bool calibrating = false, float progress = 0.f) {
    UiRenderer& R = ui.R();
    constexpr float kTwoPi = 6.2831853f;
    CardShadow(ui, card);
    R.RectBorder(card, kSurface, kCardRadius, kBorderSubtle, 1.5f);

    const bool connected = hand.thumbstickActive && !hand.isHand;
    const Vec2 raw = connected && std::isfinite(hand.thumbstick.x) && std::isfinite(hand.thumbstick.y) ? hand.thumbstick : Vec2{};
    const Vec2 out = ApplyThumbstickDeadzone(raw, deadzone);
    const double rawMagnitude = StickMagnitude(raw);
    const float rawMag = static_cast<float>(std::min(rawMagnitude, 1.0));
    const float outMag = static_cast<float>(std::min(StickMagnitude(out), 1.0));
    const bool caughtDrift = connected && rawMag > 0.005f && outMag <= 1e-5f;
    const bool outputting = connected && outMag > 1e-5f;

    const std::string statusText = !connected ? Tr("ctrl.noStick") : outputting ? Tr("ctrl.active")
                                       : caughtDrift  ? Tr("ctrl.filtered")
                                                      : Tr("ctrl.centered");
    const Color statusColor = !connected ? kMuted : outputting ? kGood : caughtDrift ? kWarn : kMuted;
    const Color statusBg = !connected ? kQuiet : outputting ? kGoodBg : caughtDrift ? kWarnBg : kSurfaceElevated;
    const Color statusEdge = !connected ? kBorderSubtle : statusColor.WithAlpha(0.45f);
    // The status rides in a pill at the right; the title takes what's left, so long
    // translations of either never collide.
    const float pillLead = connected ? 24.f : 0.f;
    const float pillMaxW = std::max(120.f, card.w * 0.48f);
    const float pillTextW = std::min(R.Measure(statusText, 19, Face::SemiBold), std::max(24.f, pillMaxW - pillLead - 24.f));
    const float pillW = pillTextW + pillLead + 24.f;
    R.TextIn(title, {card.x + 20, card.y + 14, std::max(40.f, card.w - pillW - 52.f), 34}, 24, kText, Face::SemiBold);
    Pill(ui, card.Right() - 18.f - pillW, card.y + 15.f, statusText, statusBg, statusColor, statusEdge, connected ? "dot" : nullptr, 19.f, 30.f, pillMaxW);

    constexpr float radius = 92.f;
    const float cx = card.x + card.w * 0.5f;
    const float cy = card.y + 154.f;
    R.Circle(cx, cy, radius, kSurfaceElevated);
    R.Arc(cx, cy, radius, 2.5f, 0.f, kTwoPi, connected ? kEdge : kLine);
    // Half travel: where the stick reads full tilt.
    R.Arc(cx, cy, radius * 0.5f, 1.5f, 0.f, kTwoPi, kEdge.WithAlpha(0.4f));
    const Color axisColor = kEdge.WithAlpha(0.35f);
    R.RectFill({cx - radius + 6.f, cy - 0.75f, (radius - 6.f) * 2.f, 1.5f}, axisColor);
    R.RectFill({cx - 0.75f, cy - radius + 6.f, 1.5f, (radius - 6.f) * 2.f}, axisColor);
    R.Circle(cx, cy, 3.f, kFaint);

    const float dz = ClampStickDeadzone(deadzone);
    if (dz > 0.001f) {
        const float dzRadius = dz * radius;
        R.Circle(cx, cy, dzRadius, kAccent.WithAlpha(0.18f));
        R.Arc(cx, cy, dzRadius, 2.2f, 0.f, kTwoPi, kAccent);
    }

    if (connected) {
        const float rawScale = rawMagnitude > 1.0 ? static_cast<float>(1.0 / rawMagnitude) : 1.f;
        const float rawX = cx + raw.x * rawScale * radius;
        const float rawY = cy - raw.y * rawScale * radius;
        if (outputting) {
            R.Circle(rawX, rawY, 5.f, kFaint.WithAlpha(0.55f));
            const float outX = cx + out.x * radius;
            const float outY = cy - out.y * radius;
            R.Circle(outX, outY, 8.5f, kGood);
            R.Circle(outX, outY, 3.2f, kSurface);
        } else if (caughtDrift) {
            R.Circle(rawX, rawY, 7.5f, kWarn);
            R.Circle(rawX, rawY, 2.8f, kPanel);
        } else {
            R.Circle(rawX, rawY, 5.5f, kMuted);
        }
    }

    char rawBuf[160];
    char outBuf[160];
    snprintf(rawBuf, sizeof(rawBuf), "%s  %+.2f, %+.2f (%d%%)", Tr("ctrl.raw"), raw.x, raw.y,
             int(std::round(rawMag * 100.f)));
    const float safeProgress = std::clamp(std::isfinite(progress) ? progress : 0.f, 0.f, 1.f);
    if (calibrating) snprintf(outBuf, sizeof(outBuf), "%s  %.0f%%", Tr("ctrl.calibrating"), safeProgress * 100.f);
    else snprintf(outBuf, sizeof(outBuf), "%s  %+.2f, %+.2f", Tr("ctrl.output"), out.x, out.y);
    const float infoY = cy + radius + 14.f;
    R.TextIn(rawBuf, {card.x + 12.f, infoY, card.w - 24.f, 24.f}, 20, caughtDrift ? kWarn : kMuted, Face::Medium, Align::Center);
    R.TextIn(outBuf, {card.x + 12.f, infoY + 25.f, card.w - 24.f, 24.f}, 20, calibrating ? kAccent : outputting ? kGood : kFaint, Face::Medium, Align::Center);
}

void PageControllers(Ui& ui, const Rect& body) {
    App& app = *g_app;
    HeadsetSettings& s = app.Settings();
    UiRenderer& R = ui.R();
    static float contentBottom = 0;
    bool& dragDeadzoneDirty = g_ctrlDeadzoneDirty;
    const float scroll = ui.BeginScroll("controllers", ScrollViewport(body), std::max(0.f, contentBottom - body.y), false);
    const float topY = body.y - scroll;
    R.Text(Tr("ctrl.title"), body.x, topY, 28, kText, Face::SemiBold);
    const float subH = R.WrapText(Tr("ctrl.subtitle"), {body.x, topY + 40, body.w, 80}, 20, kMuted, Face::Medium, 26);

    const float gap = 24.f;
    const float cardW = (body.w - gap) * 0.5f;
    const Rect card{body.x, topY + 40 + std::max(32.f, subH) + 12.f, cardW, 314};
    const HandInput& leftHand = app.Input().Hand(0);
    const HandInput& rightHand = app.Input().Hand(1);
    const bool calibrating = app.StickCalibrationActive();
    // Redraw continuously while calibrating or while either stick is moving; idle sticks stay at 10 Hz.
    static Vec2 prevStick[2]{};
    static bool prevActive[2]{false, false};
    const bool stickMoved =
        leftHand.thumbstickActive != prevActive[0] || rightHand.thumbstickActive != prevActive[1] ||
        std::fabs(leftHand.thumbstick.x - prevStick[0].x) > 1e-4f || std::fabs(leftHand.thumbstick.y - prevStick[0].y) > 1e-4f ||
        std::fabs(rightHand.thumbstick.x - prevStick[1].x) > 1e-4f || std::fabs(rightHand.thumbstick.y - prevStick[1].y) > 1e-4f;
    prevActive[0] = leftHand.thumbstickActive; prevActive[1] = rightHand.thumbstickActive;
    prevStick[0] = leftHand.thumbstick; prevStick[1] = rightHand.thumbstick;
    if (calibrating || stickMoved) ui.RequestRedraw();
    DrawStickCard(ui, card, Tr("ctrl.leftStick"), leftHand, s.leftStickDeadzone, app.StickCalibrationActive(0),
                  app.StickCalibrationProgress(0));
    DrawStickCard(ui, {card.x + cardW + gap, card.y, cardW, card.h}, Tr("ctrl.rightStick"), rightHand,
                  s.rightStickDeadzone, app.StickCalibrationActive(1), app.StickCalibrationProgress(1));

    Column c{body.x, card.Bottom() + 16, body.w};
    OpeningCard(ui, c, "ctrl-controls", Tr("nav.controllers"), "tune");
    bool dirty = false;
    if (CheckRow(ui, c, "ctrl-link", Tr("ctrl.linkBoth"), s.linkStickDeadzone, {}, !calibrating)) {
        app.CancelStickCalibration();
        if (s.linkStickDeadzone) {
            const float linked = ClampStickDeadzone(std::max(s.leftStickDeadzone, s.rightStickDeadzone));
            s.leftStickDeadzone = s.rightStickDeadzone = linked;
        }
        dirty = true;
    }
    c.y += 6;
    const bool leftAvailable = leftHand.thumbstickActive && !leftHand.isHand;
    const bool rightAvailable = rightHand.thumbstickActive && !rightHand.isHand;
    const bool canCalibrate = leftAvailable || rightAvailable;
    ButtonRow b{c.x, c.y};
    if (b.Add(ui, "ctrl-auto", calibrating ? Tr("ctrl.calibrating") : Tr("ctrl.autoCalibrate"), ButtonStyle::Primary,
              !calibrating && canCalibrate)) {
        app.StartStickCalibration();
    }
    if (b.Add(ui, "ctrl-reset", Tr("ctrl.reset"), ButtonStyle::Secondary)) {
        app.CancelStickCalibration();
        s.leftStickDeadzone = s.rightStickDeadzone = 0.f;
        dragDeadzoneDirty = false;
        dirty = true;
    }
    c.bottom = std::max(c.bottom, c.y + 54.f);
    c.y += 62;

    if (s.linkStickDeadzone) {
        float dz = ClampStickDeadzone(s.leftStickDeadzone);
        if (BarRow(ui, c, "ctrl-dz-both", Tr("ctrl.deadzoneBoth"), dz, 0.f, kMaxStickDeadzone, 0.01f, Percent(dz),
                   !calibrating)) {
            app.CancelStickCalibration();
            s.leftStickDeadzone = s.rightStickDeadzone = ClampStickDeadzone(dz);
            dragDeadzoneDirty = true;
        }
    } else {
        float leftDz = ClampStickDeadzone(s.leftStickDeadzone);
        if (BarRow(ui, c, "ctrl-dz-left", Tr("ctrl.deadzoneLeft"), leftDz, 0.f, kMaxStickDeadzone, 0.01f,
                   Percent(leftDz), !calibrating)) {
            app.CancelStickCalibration();
            s.leftStickDeadzone = ClampStickDeadzone(leftDz);
            dragDeadzoneDirty = true;
        }
        float rightDz = ClampStickDeadzone(s.rightStickDeadzone);
        if (BarRow(ui, c, "ctrl-dz-right", Tr("ctrl.deadzoneRight"), rightDz, 0.f, kMaxStickDeadzone, 0.01f,
                   Percent(rightDz), !calibrating)) {
            app.CancelStickCalibration();
            s.rightStickDeadzone = ClampStickDeadzone(rightDz);
            dragDeadzoneDirty = true;
        }
    }
    if (dragDeadzoneDirty && !ui.IsHeld("ctrl-dz-both") && !ui.IsHeld("ctrl-dz-left") && !ui.IsHeld("ctrl-dz-right")) {
        dragDeadzoneDirty = false;
        dirty = true;
    }
    ClosingCard(ui, c);
    contentBottom = c.y + scroll;
    ui.EndScroll();
    if (dirty) app.SaveSettings();
}

bool PageGeneral(Ui& ui, const Rect& body) {
    App& app = *g_app;
    HeadsetSettings& s = app.Settings();
    bool changed = false;
    const float gap = 24, w = (body.w - gap) / 2;
    // The page fit exactly until the language row arrived; a longer language scrolls now.
    // The content height comes from the frame before: layout only moves when the language
    // does. No drag to scroll: the trigger pull alone moves the ray past the drag
    // threshold, which would cancel every press on the page. Stick scrolling is enough.
    static float contentBottom = 0;
    const float scroll = ui.BeginScroll("general", ScrollViewport(body), std::max(0.f, contentBottom - body.y), false);
    // A hairline between groups inside one card.
    auto rule = [&](Column& col) {
        col.y += 2.f;
        ui.R().RectFill({col.x, col.y, col.w, 1.f}, kLine);
        col.bottom = std::max(col.bottom, col.y + 1.f);
        col.y += 14.f;
    };
    Column l{body.x, body.y - scroll, w};
    OpeningCard(ui, l, "general-audio", Tr("general.audioSection"), "volume_up");
    changed |= CheckRow(ui, l, "audio", Tr("general.playSound"), s.streamAudio);
    l.y += 8;
    float v = std::clamp(s.volume, rc::bounds::kSpeakerVolumeMin, rc::bounds::kSpeakerVolumeMax);
    const bool volumeActive = s.streamAudio || (s.micPassthrough && Platform::HasMicPermission() && s.micMonitor);
    if (BarRow(ui, l, "volume", Tr("general.volume"), v, rc::bounds::kSpeakerVolumeMin, rc::bounds::kSpeakerVolumeMax,
               0.05f, Percent(v), volumeActive, 1.f)) {
        s.volume = std::clamp(v, rc::bounds::kSpeakerVolumeMin, rc::bounds::kSpeakerVolumeMax);
        app.ApplyAudioRuntimeFromSettings();
        g_generalSaveDirty = true;
    }
    rule(l);
    const bool micAllowed = Platform::HasMicPermission();
    // Without the permission the box shows off and can't be changed.
    bool mic = s.micPassthrough && micAllowed;
    // The connected PC reports which virtual microphone it routes to.
    std::string micName = "RinCast Microphone";
    const json& info = app.ServerInfo();
    if (info.is_object()) {
        const auto ad = info.find("audioDriver");
        if (ad != info.end() && JsonString(*ad, "devices") == "steam")
            micName = "Steam Streaming Microphone";
    }
    const char* settingsName = app.Device().SettingsName();
    if (CheckRow(ui, l, "mic", Tr("general.useMic"), mic,
                 micAllowed ? Trf("general.micOnPc", {{"mic", micName}})
                            : Trf("general.micPermission", {{"where", std::string(settingsName ? settingsName : "")}}),
                 micAllowed)) {
        s.micPassthrough = mic;
        changed = true;
    }
    l.y += 8;
    float mv = std::clamp(s.micVolume, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax);
    if (BarRow(ui, l, "micvolume", Tr("general.micVolume"), mv, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax,
               0.05f, Percent(mv), mic, 1.f)) {
        s.micVolume = std::clamp(mv, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax);
        app.ApplyAudioRuntimeFromSettings();
        g_generalStreamDirty = true;
    }
    float ns = std::clamp(s.micNoiseStrength, rc::bounds::kMicNoiseStrengthMin, rc::bounds::kMicNoiseStrengthMax);
    const std::string nsValue = ns <= 0.005f ? Tr("general.micNoiseOff") : Percent(ns);
    if (BarRow(ui, l, "mic-ns", Tr("general.micNoise"), ns, rc::bounds::kMicNoiseStrengthMin,
               rc::bounds::kMicNoiseStrengthMax, 0.05f, nsValue, mic, rc::bounds::kMicNoiseStrengthDefault)) {
        s.micNoiseStrength = std::clamp(ns, rc::bounds::kMicNoiseStrengthMin, rc::bounds::kMicNoiseStrengthMax);
        s.micNoiseSuppression = rc::bounds::NoiseStrengthToLegacyLevel(s.micNoiseStrength);
        app.ApplyAudioRuntimeFromSettings();
        g_generalStreamDirty = true;
    }
    bool mon = s.micMonitor;
    if (CheckRow(ui, l, "mic-monitor", Tr("general.micMonitor"), mon, Tr("general.micMonitorHint"), mic)) {
        s.micMonitor = mon;
        changed = true;
    }
    changed |= CheckRow(ui, l, "mic-agc", Tr("general.autoGain"), s.micAutoGain);
    ClosingCard(ui, l);

    OpeningCard(ui, l, "general-controllers", Tr("general.controllersSection"), "tune");
    changed |= CheckRow(ui, l, "haptics", Tr("general.haptics"), s.haptics);
    l.y += 8;
    float sp = std::clamp(s.scrollSpeed, 0.3f, 3.f);
    char spHint[16];
    snprintf(spHint, sizeof(spHint), "%.1f×", sp);
    if (BarRow(ui, l, "scroll", Tr("general.scrollSpeed"), sp, 0.3f, 3, 0.1f, spHint, true, 1.f)) {
        s.scrollSpeed = std::clamp(sp, 0.3f, 3.f);
        g_generalSaveDirty = true;
    }
    ClosingCard(ui, l);

    // SteamVR's play space; on the VR quality page there's no room. (PICO always uses the
    // stage, where its trackers are.)
    if (!app.Device().PreferStageSpace()) {
        OpeningCard(ui, l, "general-tracking", Tr("vr.tracking"), "view_in_ar");
        changed |= CheckRow(ui, l, "fixed-space", Tr("vr.fixedSpace"), s.fixedPlaySpace, Tr("vr.fixedSpaceHint"));
        ClosingCard(ui, l);
    }
    Section(ui, l, Tr("general.screenshots"));
    changed |= CheckRow(ui, l, "autosend", Tr("general.autoSaveToPc"), s.autoSendScreenshots, Tr("general.autoSaveToPcHint"));
    // SteamVR's play space; on the VR quality page there's no room. (PICO always uses the
    // stage, where its trackers are.)
    if (!app.Device().PreferStageSpace()) {
        Section(ui, l, Tr("vr.tracking"));
        changed |= CheckRow(ui, l, "fixed-space", Tr("vr.fixedSpace"), s.fixedPlaySpace, Tr("vr.fixedSpaceHint"));
    }

    Column c{body.x + w + gap, body.y - scroll, w};
    OpeningCard(ui, c, "general-connecting", Tr("general.connectingSection"), "link");
    changed |= CheckRow(ui, c, "autoconnect", Tr("general.autoConnect"), s.autoConnect, Tr("general.autoConnectHint"));
    changed |= CheckRow(ui, c, "autosteamvr", Tr("general.autoSteamVr"), s.autoLaunchSteamVr, Tr("general.autoSteamVrHint"));
    {
        // The headset asks once whether RinCast may use the cable.
        using U = Platform::UsbNetwork;
        const U& u = app.UsbNetwork();
        const std::string hint = !s.usbCable ? Tr("general.usbHint.wifi")
                                 : u.state == U::Connected ? (u.kbps >= 1000000 ? Tr("general.usbHint.usb3") : Tr("general.usbHint.usb2"))
                                 : u.state == U::NotAllowed ? Tr("general.usbHint.notAllowed")
                                                            : Tr("general.usbHint.waiting");
        bool usb = s.usbCable;
        if (CheckRow(ui, c, "usbcable", Tr("general.usbCable"), usb, hint)) app.SetUsbCable(usb);
    }
    ClosingCard(ui, c);

    OpeningCard(ui, c, "general-interface", Tr("general.interfaceSection"), "settings");
    Label(ui, c, Tr("general.sizeLabel"));
    // Larger would no longer fit in view.
    static const std::vector<std::string> sizes = {"100%", "115%", "130%"};
    int sizeI = s.uiScale > 1.2f ? 2 : s.uiScale > 1.05f ? 1 : 0;
    if (RadioLine(ui, c, "uisize", Tr("general.sizeLabel"), sizes, sizeI) && sizeI >= 0 && sizeI < 3) {
        static const float sv[] = {1.f, 1.15f, 1.3f};
        s.uiScale = sv[sizeI];
        app.ApplyAccessibility();
        changed = true;
    }
    c.y += 4;
    if (CheckRow(ui, c, "contrast", Tr("general.highContrast"), s.highContrast)) {
        app.ApplyAccessibility();
        changed = true;
    }
    changed |= CheckRow(ui, c, "sounds", Tr("general.uiSounds"), s.uiSounds);
    changed |= CheckRow(ui, c, "music", Tr("general.music"), s.music, Tr("general.musicHint"));
    changed |= CheckRow(ui, c, "readaloud", Tr("general.readAloud"), s.readAloud, Tr("general.readAloudHint"));
    if (CheckRow(ui, c, "stats", Tr("general.perfOverlay"), s.showStats)) {
        app.ToggleWindow("stats", s.showStats && app.CurrentMode() != Mode::Home);
        changed = true;
    }
#ifndef RINCAST_PICO_LEGACY
    rule(c);
    if (CheckRow(ui, c, "compat-plain-xr", Tr("general.compatPlainXr"), s.compatPlainOpenXr,
                 Tr("general.compatPlainXrHint"))) {
        changed = true;
        app.PostNotice(Tr("general.compatPlainXrHint"));
    }
#endif
    rule(c);
    // The language, named in its own words so it's findable in any UI. What's selected is
    // the stored choice: with "auto", the radio stays on "auto" even though the resolved
    // language is a concrete one.
    Label(ui, c, Tr("general.language"));
    size_t langCount = 0;
    const auto* langs = LanguageChoices(langCount);
    if (!langs) langCount = 0;
    std::vector<std::string> langNames;
    langNames.reserve(langCount + 1);
    // Index 0 is "auto", which follows the headset's system language.
    langNames.push_back(Tr("language.auto"));
    int langI = 0;
    for (size_t i = 0; i < langCount; i++) {
        langNames.push_back(langs[i].name);
        if (s.language == langs[i].code) langI = int(i) + 1;
    }
    if (RadioLine(ui, c, "language", Tr("general.language"), langNames, langI) &&
        langI >= 0 && size_t(langI) <= langCount) {
        s.language = langI == 0 ? "auto" : langs[size_t(langI) - 1].code;
        SetLanguage(s.language, Platform::SystemLocale());
        changed = true;
    }
    ClosingCard(ui, c);
    // Hand the measured content height to the next frame, for the scroll range.
    // The columns start scrolled, so their end positions come back up by the offset.
    contentBottom = std::max(l.y, c.y) + scroll;
    ui.EndScroll();
    if (g_generalStreamDirty && !ui.IsHeld("micvolume") && !ui.IsHeld("mic-ns")) {
        g_generalStreamDirty = false;
        g_generalSaveDirty = false;
        changed = true;
    }
    if (changed) {
        g_generalSaveDirty = false;
    } else if (g_generalSaveDirty && !ui.IsHeld("volume") && !ui.IsHeld("scroll")) {
        g_generalSaveDirty = false;
        app.SaveSettings();
    }
    return changed;
}

void PageAccount(Ui& ui, const Rect& body) {
    App& app = *g_app;
    HeadsetSettings& s = app.Settings();
    UiRenderer& R = ui.R();
    const auto st = app.Account().State();
    const float cw = std::min(body.w, 720.f);
    const float x = body.x + (body.w - cw) * 0.5f;
    const float pad = 26.f;
    const float tx = x + pad;
    const float tw = cw - pad * 2.f;
    // One card per state: a 52 px icon badge beside the 28 px headline, then the state's
    // note and controls, so signing in reads as a single focused prompt.
    auto plate = [&](float top, float h) {
        const Rect box{x, top, cw, h};
        CardShadow(ui, box);
        R.RectBorder(box, kSurface, kCardRadius, kBorderSubtle, 1.5f);
    };
    auto head = [&](float top, const char* icon, const std::string& title, const Color& tone, bool busy = false) {
        R.Circle(tx + 26.f, top + 26.f, 26.f, kSurfaceElevated);
        R.Icon(icon, tx + 26.f, top + 26.f, 26.f, tone);
        const float titleW = tw - 68.f - (busy ? 36.f : 0.f);
        R.TextIn(title, {tx + 68.f, top, std::max(60.f, titleW), 52.f}, 28, kText, Face::SemiBold);
        if (busy) {
            const float offset = std::min(R.Measure(title, 28, Face::SemiBold), std::max(0.f, titleW - 32.f));
            ui.Spinner(tx + 68.f + offset + 22.f, top + 26.f, 13.f, kAccent);
        }
    };
    switch (st) {
        case Cloud::SignInState::SignedOut:
        case Cloud::SignInState::Error: {
            const float top = body.y;
            const float headTop = top + pad;
            const float noteTop = headTop + 52.f + 18.f;
            const std::vector<std::string> noteLines = R.WrapLines(Tr("account.reachHint"), tw, 21, Face::Medium, 29);
            const float noteH = float(noteLines.size()) * 29.f;
            const std::string err = st == Cloud::SignInState::Error ? app.Account().Error() : std::string();
            const float errTop = noteTop + noteH + 10.f;
            const std::vector<std::string> errLines = err.empty() ? std::vector<std::string>{} : R.WrapLines(err, tw, 21, Face::Medium, 29);
            const float errH = float(errLines.size()) * 29.f;
            const float btnTop = errTop + (err.empty() ? 0.f : errH + 8.f) + 20.f;
            plate(top, btnTop + 54.f + pad - top);
            head(headTop, "cloud", Tr("account.reachTitle"), st == Cloud::SignInState::Error ? kDanger : kAccent);
            R.DrawWrappedLines(noteLines, {tx, noteTop, tw, noteH + 4.f}, 21, kMuted, Face::Medium, 29);
            if (!errLines.empty()) R.DrawWrappedLines(errLines, {tx, errTop, tw, errH + 4.f}, 21, kDanger, Face::Medium, 29);
            ButtonRow b{tx, btnTop};
            if (b.Add(ui, "getcode", Tr("btn.signIn"), ButtonStyle::Primary)) app.Account().BeginSignIn();
            break;
        }
        case Cloud::SignInState::RequestingCode: {
            const float top = body.y;
            const float headTop = top + pad;
            plate(top, headTop + 52.f + pad - top);
            head(headTop, "cloud", Tr("account.gettingCode"), kAccent, true);
            break;
        }
        case Cloud::SignInState::WaitingForApproval: {
            const float top = body.y;
            const float headTop = top + pad;
            const std::string code = app.Account().UserCode();
            // Only announce a code that has actually arrived: right after re-entering this
            // state the code is still empty, and reading a blank would be noise.
            static std::string announced;
            if (!code.empty() && code != announced) {
                announced = code;
                std::string spaced;
                for (char c : code) if (c != '-') { spaced += c; spaced += ' '; }
                ui.Announce(Trf("account.codeAnnounce", {{"code", spaced}}));
            }
            std::string url = app.Account().VerificationUrl();
            const size_t scheme = url.find("://");
            if (scheme != std::string::npos) url = url.substr(scheme + 3);
            const std::string goTo = Trf("account.goTo", {{"url", url}});
            const float boxTop = headTop + 52.f + 20.f;
            const Rect codeBox{tx, boxTop, tw, 104.f};
            const float urlTop = codeBox.Bottom() + 14.f;
            const std::vector<std::string> urlLines = R.WrapLines(goTo, tw - 32.f, 21, Face::Medium, 30);
            const float urlTextH = float(urlLines.size()) * 30.f;
            const Rect urlBox{tx, urlTop, tw, urlTextH + 24.f};
            const float waitTop = urlBox.Bottom() + 20.f;
            const float btnTop = waitTop + 38.f;
            plate(top, btnTop + 54.f + pad - top);
            head(headTop, "account_circle", Tr("account.enterCode"), kAccent);
            R.RectBorder(codeBox, kSurfaceElevated, kCardRadius, kAccent, 2.f);
            {
                float size = 70.f;
                const float codeW = R.Measure(code, size, Face::SemiBold);
                if (codeW > tw - 28.f) size = std::max(28.f, size * (tw - 28.f) / codeW);
                R.TextIn(code, {codeBox.x + 8.f, codeBox.y, codeBox.w - 16.f, codeBox.h}, size, kText, Face::SemiBold, Align::Center);
            }
            R.RectBorder(urlBox, kSurfaceElevated, kRadius, kBorderSubtle, 1.5f);
            R.DrawWrappedLines(urlLines, {urlBox.x + 16.f, urlBox.y + 12.f, urlBox.w - 32.f, urlTextH + 4.f}, 21, kMuted, Face::Medium, 30);
            const std::string wait = Tr("account.waitingConfirm");
            R.Text(wait, tx, waitTop, 21, kText, Face::Medium);
            ui.Spinner(tx + R.Measure(wait, 21, Face::Medium) + 24.f, waitTop + 13.f, 11.f, kAccent);
            ButtonRow b{tx, btnTop};
            if (b.Add(ui, "cancel-signin", Tr("btn.cancel"))) app.Account().CancelSignIn();
            break;
        }
        case Cloud::SignInState::SignedIn: {
            const float top = body.y;
            const float headTop = top + pad;
            const float btnTop = headTop + 52.f + 26.f;
            plate(top, btnTop + 54.f + pad - top);
            R.Circle(tx + 26.f, headTop + 26.f, 26.f, kSurfaceElevated);
            R.Icon("account_circle", tx + 26.f, headTop + 26.f, 26.f, kAccent);
            R.Circle(tx + 68.f + 5.f, headTop + 26.f, 5.f, kGood);
            R.TextIn(Trf("account.signedInAs", {{"name", app.Account().UserName()}}),
                     {tx + 68.f + 20.f, headTop, tw - 88.f, 52.f}, 28, kText, Face::SemiBold);
            float& signOutArmed = g_signOutArmed;
            const bool armed = ui.Time() - signOutArmed < 4.f;
            ButtonRow b{tx, btnTop};
            if (b.Add(ui, "signout", armed ? Tr("btn.signOutAgain") : Tr("btn.signOut"),
                      armed ? ButtonStyle::Danger : ButtonStyle::Secondary)) {
                if (armed) {
                    signOutArmed = -100.f;
                    app.Account().SignOut();
                } else {
                    signOutArmed = ui.Time();
                }
            }
            if (armed) ArmBar(ui, b.last, signOutArmed);
            break;
        }
    }
    if (s.cloudServer != HeadsetSettings{}.cloudServer) R.TextIn(Trf("account.serverLine", {{"server", s.cloudServer}}), {body.x, body.Bottom() - 30, body.w, 30}, 18, kMuted);
}

void PageHelp(Ui& ui, const Rect& body) {
    App& app = *g_app;
    UiRenderer& R = ui.R();
    static float contentBottom = 0;
    const float scroll = ui.BeginScroll("help", ScrollViewport(body), std::max(0.f, contentBottom - body.y), false);
    Column l{body.x, body.y - scroll, body.w};
    struct Line {
        const char* input;
        const char* action;
    };
    static const Line lines[] = {{"help.input1", "help.action1"},
                                 {"help.input2", "help.action2"},
                                 {"help.input3", "help.action3"},
                                 {"help.input4", "help.action4"},
                                 {"help.input5", "help.action5"},
                                 {"help.input6", "help.action6"},
                                 {"help.input7", "help.action7"},
                                 {"help.input8", "help.action8"},
                                 {"help.input9", "help.action9"},
                                 {"help.input10", "help.action10"}};
    OpeningCard(ui, l, "help-shortcuts", Tr("help.section"), "info");
    {
        const float actionX = l.x + 10.f;
        const float actionW = std::min(300.f, (l.w - 20.f) * 0.34f);
        const float inputX = actionX + actionW + 18.f;
        const float inputW = std::max(60.f, l.x + l.w - 10.f - inputX);
        for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); ++i) {
            const std::string action = Tr(lines[i].action);
            const std::string input = Tr(lines[i].input);
            const float hAction = WrapHeight(ui, action, actionW, 21, 28);
            const std::vector<std::string> inputLines = R.WrapLines(input, inputW, 21, Face::Medium, 28);
            const float hInput = float(inputLines.size()) * 28.f;
            const float rowH = std::max(std::max(hAction, hInput), 28.f) + 16.f;
            if (i % 2 == 0) R.RectFill({l.x - 8.f, l.y, l.w + 16.f, rowH}, kSurfaceElevated.WithAlpha(0.45f), kRadius);
            R.WrapText(action, {actionX, l.y + 8.f, actionW, hAction + 4.f}, 21, kText, Face::SemiBold, 28);
            R.DrawWrappedLines(inputLines, {inputX, l.y + 8.f, inputW, hInput + 4.f}, 21, kMuted, Face::Medium, 28);
            l.bottom = std::max(l.bottom, l.y + rowH);
            l.y += rowH;
        }
    }
    ClosingCard(ui, l);

    OpeningCard(ui, l, "help-about", std::string("RinCast ") + kVersion, nullptr);
    {
        const float top = l.y;
        Logo(ui, l.x + 26.f, top + 24.f, 56.f);
        Pill(ui, l.x + 68.f, top + 9.f, RINCAST_BUILD_ID, kSurfaceElevated, kMuted, kBorderSubtle, nullptr, 19.f, 30.f,
             std::max(80.f, l.w - 68.f));
        l.bottom = std::max(l.bottom, top + 52.f);
        l.y = top + 64.f;
    }
    // Update check: one button, one short status line, and a link only when there is an update.
    {
        const int state = app.UpdateState();
        const bool checking = state == static_cast<int>(update::State::Checking);
        ButtonRow ub{l.x, l.y};
        ub.maxRight = l.x + l.w;
        if (ub.Add(ui, "help-update-check", Tr(checking ? "update.checking" : "update.button"),
                   ButtonStyle::Secondary, !checking, "refresh")) {
            app.CheckForUpdate();
        }
        l.bottom = std::max(l.bottom, ub.last.Bottom());
        l.y = ub.last.Bottom() + 12.f;
        if (state == static_cast<int>(update::State::UpToDate)) {
            R.TextIn(Tr("update.latest"), {l.x, l.y, l.w, 28}, 20, kGood, Face::Medium);
            l.bottom = std::max(l.bottom, l.y + 28.f);
            l.y += 40.f;
        } else if (state == static_cast<int>(update::State::Available)) {
            R.TextIn(Trf("update.available", {{"version", app.UpdateTag()}}), {l.x, l.y, l.w, 28}, 20, kText, Face::SemiBold);
            l.y += 34.f;
            ButtonRow ob{l.x, l.y};
            ob.maxRight = l.x + l.w;
            if (ob.Add(ui, "help-update-open", Tr("update.open"), ButtonStyle::Primary, true, "launch")) {
                app.OpenUpdatePage();
            }
            l.bottom = std::max(l.bottom, ob.last.Bottom());
            l.y = ob.last.Bottom() + 12.f;
        } else if (state == static_cast<int>(update::State::Failed)) {
            R.TextIn(Tr("update.failed"), {l.x, l.y, l.w, 28}, 20, kMuted, Face::Medium);
            l.bottom = std::max(l.bottom, l.y + 28.f);
            l.y += 40.f;
        }
    }
    const json& info = app.ServerInfo();
    if (info.is_object() && !info.empty()) {
        const std::string pcInfo = JsonString(info, "pcName") + ": Streamer " + JsonString(info, "version") + ", " +
                                   JsonString(info, "os") + ", " + JsonString(info, "gpu");
        const float textX = l.x + 34.f;
        const float textW = std::max(60.f, l.x + l.w - textX);
        const std::vector<std::string> pcLines = R.WrapLines(pcInfo, textW, 20, Face::Medium, 28);
        const float h = float(pcLines.size()) * 28.f;
        R.Icon("computer", l.x + 12.f, l.y + 14.f, 22.f, kAccent);
        R.DrawWrappedLines(pcLines, {textX, l.y, textW, h + 4.f}, 20, kMuted, Face::Medium, 28);
        l.bottom = std::max(l.bottom, l.y + h);
        l.y += h + 12.f;
    }
    l.y += R.WrapText(Tr("help.license"),
                      {l.x, l.y, l.w, 90}, 20, kMuted, Face::Medium, 28) + 12;
    // CC-BY: title, author, license and where to find them, for each track.
    for (const MusicTrack& t : kMusicTracks) {
        const std::string credit =
            std::string("'") + t.title + "' by Scott Buckley - released under CC-BY 4.0. www.scottbuckley.com.au";
        l.y += R.WrapText(credit, {l.x, l.y, l.w, 60}, 18, kMuted, Face::Medium, 24) + 4;
    }
    l.bottom = std::max(l.bottom, l.y);
    ClosingCard(ui, l);
    contentBottom = l.y + scroll;
    ui.EndScroll();
}

void BuildMain(Ui& ui, const Rect& r) {
    if (!g_app) return;
    App& app = *g_app;
    UiRenderer& R = ui.R();
    Background(ui, r);
    const bool connected = Connected(app);
    // A lost connection, a retry or a failure is news on any page. Decided before anything is
    // drawn so the navigation highlight and the page body show the same page this frame.
    static bool wasTrouble = false;
    const bool trouble = app.Reconnecting() || !app.ConnectionProblem().empty();
    const bool troubleJustStarted = trouble && !wasTrouble;
    if (trouble && !wasTrouble) {
        g_page = kComputers;
        ResetComputersFlow();
        ResetDisconnectArmed();
        g_stopSteamVrArmed = -100.f;
    }
    wasTrouble = trouble;
    if (troubleJustStarted) g_signOutArmed = -100.f;
    if (!connected) {
        ResetDisconnectArmed();
        g_stopSteamVrArmed = -100.f;
    }
    const bool slowLink = PoorLatency(app.LatencyDisplayMs());
    const float navW = 256, statusH = connected ? 84 : 2;
    const float statusY = r.Bottom() - statusH;
    // The navigation rail sits on its own darker layer, inset from the frame, with its
    // right corners squared off against the hairline that divides it from the page.
    R.RectFill({r.x + 2.5f, r.y + 2.5f, navW - 0.5f, r.h - 5.f}, kSidebar, kPanelRadius - 2.5f);
    R.RectFill({r.x + navW - 14.f, r.y + 2.5f, 14.f, r.h - 5.f}, kSidebar);
    R.RectFill({r.x + navW, r.y + 2.5f, 1.5f, statusY - r.y - 2.5f}, kLine);

    Logo(ui, r.x + 42.f, r.y + 42.f, 42.f);
    R.TextIn("RinCast", {r.x + 72.f, r.y + 19.f, navW - 88.f, 46.f}, 26, kText, Face::SemiBold);
    R.RectFill({r.x + 20.f, r.y + 72.f, navW - 36.f, 1.f}, kLine);

    static const char* names[kPageCount] = {"nav.pcs", "nav.games", "nav.vrQuality", "nav.desktop",
                                            "nav.environment", "nav.controllers", "nav.general", "nav.account", "nav.help"};
    static const char* const navIds[kPageCount] = {"nav-nav.pcs", "nav-nav.games", "nav-nav.vrQuality", "nav-nav.desktop",
                                                   "nav-nav.environment", "nav-nav.controllers", "nav-nav.general", "nav-nav.account", "nav-nav.help"};
    static const char* icons[kPageCount] = {"computer", "sports_esports", "high_quality", "desktop_windows",
                                            "panorama_photosphere", "tune", "settings", "account_circle", "info"};
    const bool signedIn = app.Account().State() == Cloud::SignInState::SignedIn;
    float ny = r.y + 86.f;
    for (int i = 0; i < kPageCount; i++) {
        const Rect row{r.x + 12.f, ny, navW - 24.f, 46.f};
        const char* id = navIds[i];
        const bool selected = g_page == i;
        ui.NextLabel(Tr(names[i]));
        if (ui.Row(id, row, selected)) ShowPage(app, i);
        const bool hot = ui.IsHot(id) || ui.IsHeld(id);
        if (selected) {
            if (IsLightTheme()) {
                CardShadow(ui, row, kRadius, 8.f);
                R.RectBorder(row, kSurface, kRadius, hot ? kAccent.WithAlpha(0.55f) : kBorderSubtle, 1.5f);
            } else {
                R.RectBorder(row, kSelected, kRadius, kAccent, 1.5f);
            }
            R.RectFill({row.x + 1.5f, row.y + (row.h - 26.f) * 0.5f, 4.f, 26.f}, kAccent, 2.f);
        }
        R.Icon(icons[i], row.x + 28.f, row.y + row.h * 0.5f, 22.f, selected ? kAccent : hot ? kText : kMuted);
        R.TextIn(Tr(names[i]), {row.x + 48.f, row.y, row.w - 48.f - 26.f, row.h}, 21, selected ? kText : hot ? kText : kMuted,
                 selected ? Face::SemiBold : Face::Medium);
        if (i == 0 && connected) Dot(ui, row.Right() - 16.f, row.y + row.h * 0.5f, 4.f, slowLink ? kWarn : kGood);
        if (i == 7 && signedIn) Dot(ui, row.Right() - 16.f, row.y + row.h * 0.5f, 4.f, kGood);
        ny += 46.f;
        // Session (PCs, Games) | Picture (VR quality, Desktop, Environment) | System (Controllers,
        // General, Account, Help). The second divider used to sit after Controllers, which left
        // the picture pages grouped with the controller settings and the system pages split.
        if (i == 1 || i == 4) {
            R.RectFill({r.x + 24.f, ny + 8.f, navW - 48.f, 1.f}, kLine);
            ny += 17.f;
        } else {
            ny += 3.f;
        }
    }
    if (connected) {
        R.RectFill({r.x + 24.f, statusY - 14 - 54 - 12, navW - 48.f, 1.f}, kLine);
        const Rect hideBtn{r.x + 12, statusY - 14 - 54, navW - 24, 54};
        if (ui.Button("nav-close", hideBtn, Tr("btn.hideMenu"), nullptr, ButtonStyle::Quiet)) {
            app.ToggleWindow("home", false);
            FlushPendingSaves(app);
        }
        // Quiet style draws no frame of its own; the edge (plus a hover tint) is what makes this
        // read as a button rather than dead rail space.
        R.RectFill(hideBtn, ui.IsHot("nav-close") || ui.IsHeld("nav-close") ? kAccentSubtle : kSurfaceElevated, kRadius);
        R.RectBorder(hideBtn, kSurfaceElevated, kRadius, ui.IsHot("nav-close") || ui.IsHeld("nav-close") ? kAccent.WithAlpha(0.55f) : kBorderSubtle, 1.5f);
        // Full-width status strip on the rail colour, with rounded lower corners that follow
        // the window frame.
        R.RectFill({r.x + 2.f, statusY, r.w - 4.f, statusH - 2.f}, kSidebar, kPanelRadius - 2.f);
        R.RectFill({r.x + 2.f, statusY, r.w - 4.f, kPanelRadius - 2.f}, kSidebar);
        R.RectFill({r.x + 2.5f, statusY, r.w - 5.f, 1.5f}, kLine);
        // Same card language as the computers page: three numbers across the strip.
        const auto st = app.CurrentStats();
        const double latencyEma = app.LatencyDisplayMs();  // A22: the panels show the smoothed value
        const bool latPoor = PoorLatency(latencyEma);
        std::string fpsText = st.fps > 0 ? FormatMs(st.fps) + " fps" : "–";
        if (app.Settings().frameGeneration && app.CurrentMode() == Mode::Vr && st.generatedFps > 0) {
            fpsText = FormatMs(st.fps) + "→" + FormatMs(st.fps + st.generatedFps) + " fps";
        }
        const bool fpsPoor = app.CurrentMode() == Mode::Vr && PoorFrameRate(st, app.Settings().refreshRate);
        const float capY = statusY + 10.f;
        const float capH = statusH - 22.f;
        const float stripX = r.x + navW + 16.f;
        const float stripW = r.w - navW - 32.f;
        struct Cap {
            const char* icon;
            std::string label, value;
            bool poor;
        };
        const Cap caps[3] = {{"speed", Tr("stat.latency"), latencyEma >= 0 ? FormatMs(latencyEma) + " ms" : "–", latPoor},
                             {"high_quality", Tr("stat.fps"), fpsText, fpsPoor},
                             {"network_check", Tr("stat.bitrate"), st.mbps > 0 ? FormatMs(st.mbps) + " Mbps" : "–", false}};
        // One compact strip instead of three floating cards: the same three numbers inside a
        // single edge, thin dividers between the sections, and a poor value still tints only
        // its own section.
        for (int i = 0; i < 3; i++) {
            const Cap& cap = caps[i];
            const float segW = stripW / 3.f;
            const float sx = stripX + segW * i;
            const Color tick = cap.poor ? kWarn : kAccent;
            R.Icon(cap.icon, sx + 20.f, capY + capH * 0.5f, 20.f, tick);
            R.TextIn(cap.label, {sx + 38.f, capY + 9.f, std::max(40.f, segW - 52.f), 22.f}, 16, kMuted, Face::Medium);
            R.TextIn(cap.value, {sx + 38.f, capY + 30.f, std::max(40.f, segW - 52.f), 26.f}, 21,
                     cap.poor ? kWarn : kText, Face::SemiBold);
            if (i > 0) R.RectFill({sx, capY + 10.f, 1.f, capH - 20.f}, kLine);
        }
    } else {
        const bool reconn = app.Reconnecting();
        const bool connecting = app.CurrentMode() == Mode::Connecting;
        const bool hasErr = !app.ConnectionProblem().empty();
        const std::string statusText = reconn ? Tr("computers.reconnecting")
                                              : connecting ? Tr("computers.looking")
                                                           : hasErr ? Tr("computers.couldntConnect")
                                                                    : Tr("pcDetail.offline");
        const Color pillBg = reconn ? kWarnBg : connecting ? kAccentSubtle : hasErr ? kDangerBg : kSurface;
        const Color pillFg = reconn ? kWarn : connecting ? kAccent : hasErr ? kDanger : kMuted;
        const Color pillEdge = (reconn || connecting || hasErr) ? pillFg.WithAlpha(0.35f) : kBorderSubtle;
        const Rect railCard{r.x + 14.f, r.Bottom() - 62.f, navW - 28.f, 44.f};
        CardShadow(ui, railCard, 12.f, 8.f);
        R.RectBorder(railCard, pillBg, 12.f, pillEdge, 1.25f);
        R.Circle(railCard.x + 18.f, railCard.y + railCard.h * 0.5f, 4.5f, pillFg);
        R.TextIn(statusText, {railCard.x + 32.f, railCard.y, railCard.w - 44.f, railCard.h}, 18, pillFg, Face::SemiBold);
    }

    // Active page header strip: immediately communicates current section in VR.
    const Rect header{r.x + navW + 36.f, r.y + 18.f, r.w - navW - 72.f, 44.f};
    R.Circle(header.x + 16.f, header.y + 20.f, 16.f, kAccentSubtle);
    R.Icon(icons[g_page], header.x + 16.f, header.y + 20.f, 20.f, kAccent);
    float pillReserve = 0.f;
    if (connected && g_page != kComputers) {
        const std::string& pcName = app.Client().ServerName();
        const float maxPillW = 280.f;
        const float tw = std::min(R.Measure(pcName, 18.f, Face::SemiBold), maxPillW - 48.f);
        const float pw = tw + 48.f;
        const Color liveTone = slowLink ? kWarn : kGood;
        Pill(ui, header.Right() - pw, header.y + 5.f, pcName,
             slowLink ? kWarnBg : kGoodBg, liveTone, liveTone.WithAlpha(0.35f), "dot", 18.f, 30.f, maxPillW);
        pillReserve = pw + 16.f;
    }
    R.TextIn(Tr(names[g_page]), {header.x + 44.f, header.y + 2.f, std::max(80.f, header.w - 44.f - pillReserve), 36.f},
             26, kText, Face::SemiBold);
    R.RectFill({header.x, header.Bottom() + 4.f, header.w, 1.f}, kLine);

    const Rect body{r.x + navW + 36.f, r.y + 78.f, r.w - navW - 72.f, statusY - r.y - 102.f};
    bool changed = false;
    switch (g_page) {
        case kComputers: PageComputers(ui, body); break;
        case kGames: PageGames(ui, body); break;
        case kVrGames: changed = PageVrQuality(ui, body); break;
        case kDesktop: changed = PageDesktop(ui, body); break;
        case kEnvironment: changed = PageEnvironment(ui, body); break;
        case kControllers: PageControllers(ui, body); break;
        case kGeneral: changed = PageGeneral(ui, body); break;
        case kAccount: PageAccount(ui, body); break;
        case kHelp: PageHelp(ui, body); break;
    }
    if (g_page != kVrGames) FlushVrQualitySettings(app);
    if (g_ctrlDeadzoneDirty && g_page != kControllers) {
        g_ctrlDeadzoneDirty = false;
        app.SaveSettings();
    }
    if (g_desktopSaveDirty && g_page != kDesktop) {
        g_desktopSaveDirty = false;
        app.SaveSettings();
    }
    if (g_envSaveDirty && g_page != kEnvironment) {
        g_envSaveDirty = false;
        app.SaveSettings();
    }
    if (g_generalStreamDirty && g_page != kGeneral) {
        g_generalStreamDirty = false;
        g_generalSaveDirty = false;
        app.ApplyStreamSettings();
    } else if (g_generalSaveDirty && g_page != kGeneral) {
        g_generalSaveDirty = false;
        app.SaveSettings();
    }
    if (changed) app.ApplyStreamSettings();
}

// ---- Dock ---------------------------------------------------------------------

void BuildDock(Ui& ui, const Rect& r) {
    App& app = *g_app;
    UiRenderer& R = ui.R();
    Background(ui, r);
    // Connection summary.
    const auto st = app.CurrentStats();
    const bool slow = st.latencyMs >= 80;  // the same line the PC draws
    R.TextIn(app.Client().ServerName(), {r.x + 24, r.y + 18, 176, 36}, 21, kText, Face::SemiBold);
    const std::string sub = st.latencyMs > 0 ? Trf("dock.latency", {{"ms", FormatMs(st.latencyMs)}}) + (slow ? Tr("net.slowSuffix") : "") : app.Client().IsVpn() ? Tr("pcDetail.vpn") : app.Client().IsRemote() ? Tr("net.overInternet") : Tr("net.connected");
    R.TextIn(sub, {r.x + 24, r.y + 54, 176, 30}, 19, slow ? kWarn : kMuted);
    R.RectFill({r.x + 212, r.y + 14, 2, r.h - 28}, kLine);

    struct Btn {
        const char* id;
        const char* icon;
        const char* label;
    };
    // The labels are i18n keys; "SteamVR" isn't one and Tr passes it through.
    const Btn btns[] = {{"monitors", "desktop_windows", "nav.desktop"}, {"games", "sports_esports", "nav.games"},
                        {"keyboard", "keyboard", "dock.keyboard"}, {"menu", "apps", "dock.menu"},
                        {"steamvr", "rocket_launch", app.VrRunning() ? "btn.backToVr" : "dock.steamvr"}, {"recenter", "center_focus_strong", "btn.recenter"},
                        {"disconnect", "logout", "btn.disconnect"}};
    const float bw = 100, gap = 4;
    float x = r.x + 224;
    int index = 0;
    for (const auto& b : btns) {
        // Toggles, then one-shot actions, then the way out.
        if (index == 4 || index == 6) {
            R.RectFill({x + 4, r.y + 14, 2, r.h - 28}, kLine);
            x += 14;
        }
        index++;
        const Rect br{x, r.y + 8, bw, r.h - 16};
        const std::string id = b.id;
        const bool panel = app.IsVisible("home");
        bool active = false;
        if (id == "monitors") active = app.MonitorsVisible();
        if (id == "games") active = panel && g_page == kGames;
        if (id == "keyboard") active = app.IsVisible("keyboard");
        if (id == "menu") active = panel;
        // Disconnecting takes a second press within a few seconds: it ends what you're doing.
        const bool armed = id == "disconnect" && ui.Time() - g_disconnectArmedDock < 4.f;
        if (armed) R.RectFill(br, kDangerFill, kRadius);
        if (ui.IconButton(b.id, br, armed ? "warning" : b.icon, active, armed ? Tr("btn.pressAgain") : Tr(b.label))) {
            if (id == "monitors") app.ShowMonitors(!app.MonitorsVisible());
            if (id == "games") {
                if (panel && g_page == kGames) {
                    app.ToggleWindow("home", false);
                } else {
                    ShowPage(app, kGames);
                    app.ToggleWindow("home", true);
                }
            }
            if (id == "steamvr") app.LaunchSteamVr();
            if (id == "keyboard") app.ToggleWindow("keyboard");
            if (id == "recenter") app.Recenter();
            // Back to wherever you were.
            if (id == "menu") {
                if (!panel && g_page == kGames) app.RequestGames();
                app.ToggleWindow("home", !panel);
            }
            if (id == "disconnect") {
                if (armed) app.Disconnect();
                else g_disconnectArmedDock = ui.Time();
            }
        }
        x += bw + gap;
    }
}


// ---- Stats ---------------------------------------------------------------------------

// The row reports actual output in the last stats window, not the pace policy's intent.
std::string FrameGenStatus(const App::Stats& s) {
    if (s.generatedFps > 0) {
        std::string v = Trf("stat.frameGen.active", {{"fps", FormatMs(s.generatedFps)}});
        if (s.generatedRejectedFps > 0)
            v += Trf("stat.frameGen.rejected", {{"fps", FormatMs(s.generatedRejectedFps)}});
        return v;
    }
    if (s.generatedRejectedFps > 0)
        return Trf("stat.frameGen.rejectedOnly", {{"fps", FormatMs(s.generatedRejectedFps)}});
    return Tr("stat.frameGen.standby");
}

void BuildStats(Ui& ui, const Rect& r) {
    if (!g_app) return;
    App& app = *g_app;
    UiRenderer& R = ui.R();
    Background(ui, r);
    const auto s = app.CurrentStats();
    const double latencyEma = app.LatencyDisplayMs();  // A22: the panels show the smoothed value
    std::string fps = s.fps > 0 ? FormatMs(s.fps) + " fps" : "–";
    std::string frameGen = Tr("stat.frameGen.off");
    if (app.Settings().frameGeneration) {
        frameGen = app.CurrentMode() == Mode::Vr ? FrameGenStatus(s) : "–";
        if (app.CurrentMode() == Mode::Vr && (s.fps > 0 || s.generatedFps > 0))
            fps = Trf("stat.fpsBreakdown", {{"source", FormatMs(s.fps)},
                                            {"total", FormatMs(s.fps + s.generatedFps)}});
    }
    const bool latPoor = PoorLatency(latencyEma);
    const bool fpsPoor = app.CurrentMode() == Mode::Vr && PoorFrameRate(s, app.Settings().refreshRate);
    const float innerW = std::max(80.f, r.w - 44.f);

    // Two hero tiles first: total latency and frame rate, the numbers a player glances at in VR.
    const float tileW = (innerW - 12.f) * 0.5f, tileH = 80.f, tileY = r.y + 12.f;
    auto tileLabel = [&](const char* key, const Rect& tile) {
        const std::string text = Tr(key);
        float size = 20.f;
        while (size > 15.f && R.Measure(text, size, Face::Medium) > tile.w - 28.f) size -= 1.f;
        R.TextIn(text, {tile.x + 14.f, tile.y + 8.f, tile.w - 28.f, 24.f}, size, kMuted, Face::Medium);
    };
    {
        const Rect lat{r.x + 22.f, tileY, tileW, tileH};
        CardShadow(ui, lat, kCardRadius, 10.f);
        R.RectBorder(lat, kSurface, kCardRadius, latPoor ? kWarn.WithAlpha(0.55f) : kBorderSubtle, 1.5f);
        R.RectFill({lat.x + 14.f, lat.y + 1.5f, 36.f, 3.f}, latencyEma < 0 ? kEdge : latPoor ? kWarn : kGood, 1.5f);
        tileLabel("stat.latency.total", lat);
        R.TextIn(latencyEma >= 0 ? FormatMs(latencyEma) + " ms" : "–", {lat.x + 14.f, lat.y + 32.f, lat.w - 28.f, 38.f}, 26,
                 latencyEma < 0 ? kText : latPoor ? kWarn : kGood, Face::SemiBold);

        const Rect fr{r.x + 22.f + tileW + 12.f, tileY, tileW, tileH};
        CardShadow(ui, fr, kCardRadius, 10.f);
        R.RectBorder(fr, kSurface, kCardRadius, fpsPoor ? kWarn.WithAlpha(0.55f) : kBorderSubtle, 1.5f);
        R.RectFill({fr.x + 14.f, fr.y + 1.5f, 36.f, 3.f}, fpsPoor ? kWarn : kAccent, 1.5f);
        tileLabel("stat.fps", fr);
        float fpsSize = 26.f;
        while (fpsSize > 18.f && R.Measure(fps, fpsSize, Face::SemiBold) > fr.w - 28.f) fpsSize -= 1.f;
        R.TextIn(fps, {fr.x + 14.f, fr.y + 32.f, fr.w - 28.f, 38.f}, fpsSize, fpsPoor ? kWarn : kText, Face::SemiBold);
    }

    // The rest of the numbers in one compact card, one row each.
    struct Item {
        std::string label;
        std::string value;
    };
    const Item items[] = {{Tr("stat.frameGen"), frameGen},
                          {Tr("stat.bitrate"), s.mbps > 0 ? FormatMs(s.mbps) + " Mbps" + (s.targetKbps > 0 ? " / " + std::to_string(int(s.targetKbps)) : "") : "–"},
                          {Tr("stat.decoding"), s.decodeMs > 0 ? FormatMs(s.decodeMs) + " ms" : "–"},
                          {Tr("stat.pcEncode"), s.pcEncodeMs > 0 ? FormatMs(s.pcEncodeMs) + " ms" : "–"},
                          {Tr("stat.network"), s.rttMs > 0 ? FormatMs(s.rttMs) + " ms" : "–"},
                          {Tr("stat.video"), s.codec.empty() ? "–" : s.codec + " " + PixelSize(s.width, s.height)},
                          {Tr("stat.framesLost"), std::to_string(s.pcFramesLost)}};
    const float detailY = tileY + tileH + 10.f;
    const Rect detail{r.x + 22.f, detailY, innerW, 0.f};
    const float textW = detail.w - 28.f;
    // A row is one line when its label and value fit side by side; otherwise the value drops to
    // a second line (long translations like "Frame-Generierung, 12 gen., 18 übersprungen").
    struct DetailRow {
        float h;
        bool stacked;
        float labelW;
    };
    DetailRow rows[4];
    float detailH = 8.f;
    for (int i = 0; i < 4; i++) {
        const float lw = R.Measure(items[i].label, 20, Face::Medium) + 6.f;
        const float vw = R.Measure(items[i].value, 20, Face::SemiBold);
        if (lw + vw + 8.f > textW) {
            rows[i] = {50.f, true, textW};
        } else {
            const float labelW = std::clamp(lw, 70.f, std::max(70.f, textW - 120.f));
            rows[i] = {32.f, false, labelW};
        }
        detailH += rows[i].h;
    }
    detailH += 8.f;
    const Rect detailBox{detail.x, detail.y, detail.w, detailH};
    CardShadow(ui, detailBox, kCardRadius, 10.f);
    R.RectBorder(detailBox, kSurface, kCardRadius, kBorderSubtle, 1.5f);
    float ry = detailBox.y + 8.f;
    for (int i = 0; i < 4; i++) {
        const DetailRow& row = rows[i];
        const float y = ry;
        ry += row.h;
        if (row.stacked) {
            R.TextIn(items[i].label, {detailBox.x + 14.f, y, textW, 26.f}, 20, kMuted, Face::Medium, Align::Left);
            float valueSize = 20.f;
            while (valueSize > 16.f && R.Measure(items[i].value, valueSize, Face::SemiBold) > textW) valueSize -= 1.f;
            R.TextIn(items[i].value, {detailBox.x + 14.f, y + 22.f, textW, 26.f}, valueSize, kText, Face::SemiBold, Align::Right);
        } else {
            const float valueW = std::max(40.f, textW - row.labelW - 8.f);
            float valueSize = 20.f;
            while (valueSize > 16.f && R.Measure(items[i].value, valueSize, Face::SemiBold) > valueW) valueSize -= 1.f;
            R.TextIn(items[i].label, {detailBox.x + 14.f, y + 2.f, row.labelW, 28.f}, 20, kMuted, Face::Medium, Align::Left);
            R.TextIn(items[i].value, {detailBox.x + 14.f + row.labelW + 8.f, y + 2.f, valueW, 28.f}, valueSize, kText, Face::SemiBold, Align::Right);
        }
        if (i < 3) R.RectFill({detailBox.x + 14.f, ry - 1.f, textW, 1.f}, kLine);
    }

    // The latency, stage by stage: each active stage sits on a full-width track and its share
    // of the total fills it; the biggest stands out in the accent colour.
    double total = 0, biggest = 0;
    for (double ms : s.stageMs) {
        if (!std::isfinite(ms)) continue;
        total += std::max(ms, 0.0);
        biggest = std::max(biggest, ms);
    }
    int stageCount = 0;
    if (total > 0) {
        for (double ms : s.stageMs)
            if (std::isfinite(ms) && ms >= 0) stageCount++;
    }
    const float stageY = detailY + detailH + 10.f;
    const std::string diag = app.CompatibilityDiagnostic();
    // The stage list has to end above the diagnostic strip: stacked rows (long translations)
    // shorten the rows instead of pushing the card off the bottom of the window.
    const float diagReserve = diag.empty() ? 0.f : 44.f;
    const float maxStageH = std::max(80.f, r.Bottom() - 10.f - diagReserve - stageY);
    const float stageRowH = stageCount > 0 ? std::clamp((maxStageH - 45.f) / float(stageCount), 28.f, 40.f) : 40.f;
    const float stageH = total <= 0 ? 80.f : 45.f + float(stageCount) * stageRowH;
    const Rect stageCard{r.x + 22.f, stageY, innerW, stageH};
    CardShadow(ui, stageCard, kCardRadius, 10.f);
    R.RectBorder(stageCard, kSurface, kCardRadius, kBorderSubtle, 1.5f);
    R.TextIn(Tr("stats.stages"), {stageCard.x + 14.f, stageCard.y + 8.f, stageCard.w - 28.f, 26.f}, 20, kText, Face::SemiBold);
    float y = stageCard.y + 42.f;
    if (total <= 0) {
        R.TextIn(Tr("stats.stagesWaiting"), {stageCard.x + 14.f, y, stageCard.w - 28.f, 26.f}, 18, kMuted);
    } else {
        const float trackW = stageCard.w - 28.f;
        const float rowTextH = stageRowH < 34.f ? 20.f : 24.f;
        const float rowTrackY = stageRowH < 34.f ? 21.f : 25.f;
        for (int i = 0; i < kStageCount; i++) {
            const double ms = s.stageMs[i];
            if (!std::isfinite(ms) || ms < 0) continue;
            const std::string stageLabel = Tr((std::string("stage.") + kLatencyStages[i].key).c_str());
            const std::string msText = FormatMs(ms) + " ms";
            const float valW = std::min(trackW * 0.38f, std::max(72.f, R.Measure(msText, 19, Face::SemiBold) + 4.f));
            const float stageLabelW = std::max(40.f, trackW - valW - 8.f);
            R.TextIn(stageLabel, {stageCard.x + 14.f, y, stageLabelW, rowTextH}, 19, kMuted, Face::Medium, Align::Left);
            R.TextIn(msText, {stageCard.x + 14.f + stageLabelW + 8.f, y, valW, rowTextH}, 19, kText, Face::SemiBold, Align::Right);
            R.RectFill({stageCard.x + 14.f, y + rowTrackY, trackW, 6.f}, kSurfaceElevated, 3.f);
            const float w = std::clamp(float(trackW * std::max(ms, 0.0) / total), 2.f, trackW);
            R.RectFill({stageCard.x + 14.f, y + rowTrackY, w, 6.f}, ms == biggest && ms > 0 ? kAccent : kEdge, 3.f);
            y += stageRowH;
        }
    }
    y = stageCard.Bottom() + 10.f;
    if (!diag.empty()) {
        const float availDiagH = std::max(26.f, r.Bottom() - y - 10.f);
        const std::vector<std::string> diagLines = R.WrapLines(diag, innerW - 24.f, 18, Face::Medium, 23);
        const float naturalDiagH = float(diagLines.size()) * 23.f + 18.f;
        const float diagH = std::clamp(naturalDiagH, 26.f, availDiagH);
        const Rect box{r.x + 22.f, y, innerW, diagH};
        R.RectBorder(box, kSurfaceElevated, kRadius, kBorderSubtle, 1.5f);
        if (diagH >= 46.f) {
            const Rect diagRect{box.x + 12.f, box.y + 9.f, box.w - 24.f, diagH - 14.f};
            if (WrappedFitsHeight(diagLines.size(), diagRect.h, 23.f)) R.DrawWrappedLines(diagLines, diagRect, 18, kMuted, Face::Medium, 23);
            else R.WrapText(diag, diagRect, 18, kMuted, Face::Medium, 23);
        }
        else R.TextIn(diag, {box.x + 12.f, box.y, box.w - 24.f, diagH}, 18, kMuted);
    }
}

// ---- Notices ---------------------------------------------------------------------------

void BuildNotices(Ui& ui, const Rect& r) {
    if (!g_app) return;
    App& app = *g_app;
    UiRenderer& R = ui.R();
    if (app.Notices().empty()) return;
    const Notice n = app.Notices().back();
    const Color tone = n.level == "error" ? kDanger : n.level == "warning" ? kWarn : kAccent;
    const float fade = std::clamp((n.life - n.age) * 2.f, 0.f, 1.f);
    // Softly tinted plate: semantic bar on the left, a round icon badge, then the message.
    R.RectBorder(r.Inset(1), Mix(kPanel, tone, 0.10f).WithAlpha(fade), kPanelRadius, tone.WithAlpha(0.42f * fade), 1.5f);
    R.RectFill({r.x + 12.f, r.y + 16.f, 4.f, r.h - 32.f}, tone.WithAlpha(fade), 2.f);
    const float cy = r.y + r.h * 0.5f;
    R.Circle(r.x + 56.f, cy, 24.f, tone.WithAlpha(0.16f * fade));
    R.Icon(n.level == "error" ? "error" : n.level == "warning" ? "warning" : "info", r.x + 56.f, cy, 26.f, tone.WithAlpha(fade));
    // Something to do: the action, and a way to say no to it.
    const bool actions = !n.action.empty();
    const bool stays = actions || n.level == "error";
    const std::string actionLabel =
        actions ? std::string(n.action == "vr.retry" ? Tr("btn.tryAgain")
                                                     : n.action.find("estart") != std::string::npos ? Tr("btn.restart")
                                                                                                     : Tr("btn.open"))
                : std::string();
    const float dismissOnlyW = (stays && !actions) ? std::max(114.f, ButtonWidth(ui, Tr("btn.dismiss"))) : 0.f;
    const float actionW = actions ? std::max(130.f, ButtonWidth(ui, actionLabel)) : 0.f;
    const float notNowW = actions ? std::max(114.f, ButtonWidth(ui, Tr("btn.notNow"))) : 0.f;
    const float reserveRight = actions ? (actionW + notNowW + 44.f) : stays ? (dismissOnlyW + 36.f) : 24.f;
    const Rect text{r.x + 96.f, r.y, std::max(140.f, r.w - 96.f - reserveRight), r.h};
    const std::vector<std::string> textLines = R.WrapLines(n.text, text.w, 20, Face::Medium, 27);
    const float h = float(textLines.size()) * 27.f;
    const float textY = r.y + std::max(8.f, (r.h - h) * 0.5f - (!stays ? 3.f : 0.f));
    const float textH = std::max(27.f, r.Bottom() - 8.f - textY);
    const Rect textRect{text.x, textY, text.w, textH};
    if (WrappedFitsHeight(textLines.size(), textH, 27.f)) R.DrawWrappedLines(textLines, textRect, 20, kText.WithAlpha(fade), Face::Medium, 27);
    else R.WrapText(n.text, textRect, 20, kText.WithAlpha(fade), Face::Medium, 27);
    const float btnH = std::max(1.f, r.h - 44.f);
    if (stays && !actions && ui.Button("dismiss", {r.Right() - 20.f - dismissOnlyW, r.y + 22, dismissOnlyW, btnH}, Tr("btn.dismiss"))) app.DismissNotice();
    if (actions) {
        const std::string action = n.action;
        const float actionX = r.Right() - 20.f - actionW;
        const float notNowX = actionX - 10.f - notNowW;
        if (ui.Button("dismiss", {notNowX, r.y + 22, notNowW, btnH}, Tr("btn.notNow"))) app.DismissNotice();
        else if (ui.Button("action", {actionX, r.y + 22, actionW, btnH}, actionLabel, nullptr, actionLabel == Tr("btn.restart") ? ButtonStyle::Danger : ButtonStyle::Primary)) {
            app.DismissNotice();
            app.RunAction(action);
        }
    }
    // A notice that goes away by itself shows how much of its time is left.
    if (!stays) {
        if (n.life > 0.f && n.age < n.life) ui.RequestRedraw();
        const float rem = n.life > 0.f ? std::clamp((n.life - n.age) / n.life, 0.f, 1.f) : 0.f;
        const float bw = std::max(0.f, r.w - 48.f);
        R.RectFill({r.x + 24.f, r.Bottom() - 13.f, bw, 3.f}, kText.WithAlpha(0.14f * fade), 1.5f);
        R.RectFill({r.x + 24.f, r.Bottom() - 13.f, bw * rem, 3.f}, tone.WithAlpha(0.85f * fade), 1.5f);
    }
}

// ---- VR launch ---------------------------------------------------------------------------

void BuildLaunch(Ui& ui, const Rect& r) {
    if (!g_app) return;
    App& app = *g_app;
    UiRenderer& R = ui.R();
    Background(ui, r);
    // An inset surface layer under the spinner and text gives the card some depth.
    CardShadow(ui, r.Inset(8.f), kCardRadius, 10.f);
    R.RectBorder(r.Inset(8.f), kSurface, kCardRadius, kBorderSubtle, 1.5f);
    ui.Spinner(r.x + 54.f, r.y + r.h * 0.5f, 20.f, kAccent);
    const float cancelW = std::max(180.f, ButtonWidth(ui, Tr("btn.backToDesktop")) + 36.f);
    const float textW = std::max(180.f, r.w - 96.f - cancelW - 40.f);
    R.TextIn(app.VrStateText(), {r.x + 92.f, r.y + 16.f, textW, 40.f}, 26, kText, Face::SemiBold);
    R.TextIn(Tr("launch.takeTime"), {r.x + 92.f, r.y + 56.f, textW, 30.f}, 20, kMuted);
    // SteamVR keeps starting on the PC; this only stops waiting for it here.
    if (ui.Button("launch-cancel", {r.Right() - 28.f - cancelW, r.y + (r.h - 54.f) * 0.5f, cancelW, 54.f}, Tr("btn.backToDesktop"), "desktop_windows")) app.ExitVr(true);
}

// ---- VR overlay ---------------------------------------------------------------------------

void BuildVrOverlay(Ui& ui, const Rect& r) {
    if (!g_app) return;
    App& app = *g_app;
    UiRenderer& R = ui.R();
    Background(ui, r);
    const float pad = 24;
    // The same bar on the desktop, and the quick way to change the volume or disconnect there
    // without opening the nine-page panel. A 0.6 s hold of the LEFT menu
    // button opens it (App::UpdateInput owns that wiring: `m_handState[h].menuHeld >= 0.6f`, and in
    // Mode::Desktop only h == 0 qualifies - the right menu key stays a short-press home toggle;
    // the same 0.6 s hold on EITHER hand raises this overlay in Mode::Vr). While SteamVR runs it is
    // the same bar with the way back to VR in place of the way out of it.
    const bool inVr = app.CurrentMode() == Mode::Vr;
    const std::string close = inVr ? Tr("btn.resume") : Tr("btn.hideMenu");
    const float cw = std::min(280.f, std::max(120.f, ButtonWidth(ui, close) + 36.f));
    const float closeX = r.Right() - pad - cw;
    const double latencyEma = app.LatencyDisplayMs();  // A22: the panels show the smoothed value
    // Title row: app icon + what's running, a latency pill (colour-coded), then close.
    R.Circle(r.x + pad + 18.f, r.y + 41.f, 18.f, kAccentSubtle);
    R.Icon("view_in_ar", r.x + pad + 18.f, r.y + 41.f, 22.f, kAccent);
    const float titleX = r.x + pad + 44.f;
    const bool latSlow = PoorLatency(latencyEma);
    const std::string latText = latencyEma >= 0 ? Trf("dock.latency", {{"ms", FormatMs(latencyEma)}}) : std::string();
    const float pillW = latencyEma >= 0 ? std::min(240.f, R.Measure(latText, 19, Face::SemiBold)) + 48.f : 0.f;
    const float titleMaxW = std::max(140.f, (latencyEma >= 0 ? closeX - 32.f - pillW : closeX - 16.f) - titleX);
    R.TextIn(app.VrStateText(), {titleX, r.y + 14, titleMaxW, 54}, 30, kText, Face::SemiBold);
    if (latencyEma >= 0) {
        const Color latTone = latSlow ? kWarn : kGood;
        Pill(ui, closeX - 16.f - pillW, r.y + 24.f, latText, latSlow ? kWarnBg : kGoodBg, latTone,
             latTone.WithAlpha(0.35f), "dot", 19.f, 34.f, pillW);
    }
    if (ui.Button("close", {closeX, r.y + 14, cw, 54}, close, inVr ? "play_arrow" : "close", ButtonStyle::Primary)) {
        app.ToggleWindow("vr-overlay", false);
        FlushPendingSaves(app);
    }

    // Bottom action row: size disconnect dynamically on the right and constrain the three left
    // action buttons inside [r.x + pad, dis.x - 16] so buttons never overlap in any locale.
    const bool armed = ui.Time() - g_disconnectArmedOverlay < 4.f;
    const std::string disLabel = armed ? Tr("btn.pressAgain") : Tr("btn.disconnect");
    // Wide enough for either label so arming doesn't shift the row; the icon adds 36 px.
    const float disW = std::min(280.f, std::max(ButtonWidth(ui, Tr("btn.disconnect")), ButtonWidth(ui, Tr("btn.pressAgain"))) + 36.f);
    const Rect dis{r.Right() - pad - disW, r.y + 88, disW, 54};

    const std::string modeLabel = inVr ? Tr("btn.backToDesktop") : (app.VrRunning() ? Tr("btn.backToVr") : Tr("btn.startSteamvr"));
    const std::string statsLabel = app.Settings().showStats ? Tr("vrOverlay.hidePerf") : Tr("vrOverlay.showPerf");
    float w0 = ButtonWidth(ui, modeLabel) + 36.f;
    float w2 = ButtonWidth(ui, statsLabel) + 36.f;
    const float gap = 10.f;
    const float avail = std::max(300.f, (dis.x - 16.f) - (r.x + pad) - gap);
    const float sum = w0 + w2;
    if (sum > avail) {
        const float scale = avail / sum;
        w0 *= scale;
        w2 *= scale;
    }
    float bx = r.x + pad;
    if (ui.Button(inVr ? "desktop" : "back-to-vr", {bx, r.y + 88, w0, 54}, modeLabel, inVr ? "desktop_windows" : "rocket_launch")) {
        if (inVr) app.ExitVr(true);
        else app.LaunchSteamVr();
    }
    bx += w0 + gap;
    if (ui.Button("stats", {bx, r.y + 88, w2, 54}, statsLabel, "speed")) {
        app.Settings().showStats = !app.Settings().showStats;
        app.SaveSettings();
        app.ToggleWindow("stats", app.Settings().showStats);
    }
    // The stats button shows it's on with a small accent marker under the label.
    if (app.Settings().showStats) R.RectFill({bx + 14.f, r.y + 88 + 54 - 8.f, std::max(8.f, w2 - 28.f), 3.f}, kAccent, 1.5f);
    if (ui.Button("disconnect", dis, disLabel, armed ? "warning" : "logout", armed ? ButtonStyle::Danger : ButtonStyle::Secondary)) {
        if (armed) {
            g_disconnectArmedOverlay = -100.f;
            app.Disconnect();
        } else {
            g_disconnectArmedOverlay = ui.Time();
        }
    }
    if (armed && g_disconnectArmedOverlay > -50.f) ArmBar(ui, dis, g_disconnectArmedOverlay);

    // Session tray: the mic mute toggle and the speaker and mic volume sliders on one floating
    // surface. The keyboard's quick-bar buttons are gone: the keyboard is summoned with the left
    // controller's X or a held left pinch, and a keyboard that is visible is already in front of
    // the eyes, so the old front/recenter shortcut had nothing left to do.
    const Rect tray{r.x + pad, r.y + 148.f, r.w - pad * 2.f, 76.f};
    CardShadow(ui, tray, kCardRadius, 10.f);
    R.RectBorder(tray, kSurface, kCardRadius, kBorderSubtle, 1.5f);
    HeadsetSettings& s = app.Settings();
    const bool micAllowed = Platform::HasMicPermission();
    const bool micOn = s.micPassthrough && micAllowed;
    const std::string micLabel = micOn ? Tr("vrOverlay.micOn") : Tr("vrOverlay.micOff");
    const float micW = std::min(280.f, std::max(176.f, ButtonWidth(ui, micLabel) + 36.f));
    const float trayY = tray.y + 11.f;
    const float sliderGap = 20.f;
    const float micX = tray.x + 12.f;
    const float volX = micX + micW + sliderGap;
    const float sliderW = std::max(140.f, (tray.Right() - 12.f - volX - sliderGap) * 0.5f);
    const float micVolX = volX + sliderW + sliderGap;
    const float ay = tray.y + 8.f;
    R.RectFill({volX - sliderGap * 0.5f, tray.y + 14.f, 1.f, tray.h - 28.f}, kLine);
    if (ui.Button("vr-mic", {micX, trayY, micW, 54.f}, micLabel, micOn ? "mic" : "mic_off",
                  micOn ? ButtonStyle::Primary : ButtonStyle::Secondary, micAllowed) && micAllowed) {
        s.micPassthrough = !s.micPassthrough;
        app.ApplyStreamSettings();
        // The saved-settings line says the value changed; this says where it was done.
        RC_LOGI("VR overlay: headset microphone turned %s", s.micPassthrough ? "on" : "off");
    }

    bool& vrVolDirty = g_vrVolDirty;
    const bool volEnabled = s.streamAudio || (s.micPassthrough && micAllowed && s.micMonitor);
    float vol = std::clamp(s.volume, rc::bounds::kSpeakerVolumeMin, rc::bounds::kSpeakerVolumeMax);
    const std::string volLabel = Tr("vrOverlay.volume");
    ui.NextLabel(volLabel);
    if (ui.Bar("vr-vol", {volX, ay + 20.f, sliderW, 46.f}, vol, rc::bounds::kSpeakerVolumeMin,
               rc::bounds::kSpeakerVolumeMax, 0.05f, Percent(vol), volEnabled, 1.f)) {
        s.volume = std::clamp(vol, rc::bounds::kSpeakerVolumeMin, rc::bounds::kSpeakerVolumeMax);
        app.ApplyAudioRuntimeFromSettings();
        vrVolDirty = true;
    }
    const std::string volText = Percent(vol);
    const float volPillW = std::max(52.f, R.Measure(volText, 19, Face::SemiBold) + 18.f);
    const bool volHeld = volEnabled && ui.IsHeld("vr-vol");
    const bool volHot = volEnabled && ui.IsHot("vr-vol");
    R.Icon("volume_up", volX + 9.f, ay + 12.f, 18.f, volEnabled ? (volHeld || volHot ? kText : kMuted) : kFaint);
    R.TextIn(volLabel, {volX + 26.f, ay, std::max(40.f, sliderW - 26.f - volPillW - 10.f), 24}, 20,
             volEnabled ? (volHeld || volHot ? kText : kMuted) : kFaint, Face::Medium);
    const Rect volPill{volX + sliderW - volPillW, ay - 1.f, volPillW, 25.f};
    if (volHeld) R.RectFill(volPill.Inset(-2.5f), kAccent.WithAlpha(0.18f), 15.f);
    R.RectBorder(volPill, volHeld ? kAccentSubtle : kSurfaceElevated, 12.5f,
                 volHeld ? kAccent : volHot ? kAccent.WithAlpha(0.55f) : kBorderSubtle, 1.5f);
    R.TextIn(volText, volPill, 19, !volEnabled ? kMuted : volHeld ? kAccent : kText, Face::SemiBold, Align::Center);
    if (vrVolDirty && !ui.IsHeld("vr-vol")) {
        vrVolDirty = false;
        app.SaveSettings();
    }

    bool& vrMicVolDirty = g_vrMicVolDirty;
    const bool micVolEnabled = s.micPassthrough && micAllowed;
    float micVol = std::clamp(s.micVolume, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax);
    const std::string micVolLabel = Tr("vrOverlay.micVolume");
    ui.NextLabel(micVolLabel);
    if (ui.Bar("vr-mic-vol", {micVolX, ay + 20.f, sliderW, 46.f}, micVol, rc::bounds::kMicVolumeMin,
               rc::bounds::kMicVolumeMax, 0.05f, Percent(micVol), micVolEnabled, 1.f)) {
        s.micVolume = std::clamp(micVol, rc::bounds::kMicVolumeMin, rc::bounds::kMicVolumeMax);
        app.ApplyAudioRuntimeFromSettings();
        vrMicVolDirty = true;
    }
    const std::string micVolText = Percent(micVol);
    const float micPillW = std::max(52.f, R.Measure(micVolText, 19, Face::SemiBold) + 18.f);
    const bool micHeld = micVolEnabled && ui.IsHeld("vr-mic-vol");
    const bool micHot = micVolEnabled && ui.IsHot("vr-mic-vol");
    R.Icon("mic", micVolX + 9.f, ay + 12.f, 18.f, micVolEnabled ? (micHeld || micHot ? kText : kMuted) : kFaint);
    R.TextIn(micVolLabel, {micVolX + 26.f, ay, std::max(40.f, sliderW - 26.f - micPillW - 10.f), 24}, 20,
             micVolEnabled ? (micHeld || micHot ? kText : kMuted) : kFaint, Face::Medium);
    const Rect micPill{micVolX + sliderW - micPillW, ay - 1.f, micPillW, 25.f};
    if (micHeld) R.RectFill(micPill.Inset(-2.5f), kAccent.WithAlpha(0.18f), 15.f);
    R.RectBorder(micPill, micHeld ? kAccentSubtle : kSurfaceElevated, 12.5f,
                 micHeld ? kAccent : micHot ? kAccent.WithAlpha(0.55f) : kBorderSubtle, 1.5f);
    R.TextIn(micVolText, micPill, 19, !micVolEnabled ? kMuted : micHeld ? kAccent : kText, Face::SemiBold, Align::Center);
    if (vrMicVolDirty && !ui.IsHeld("vr-mic-vol")) {
        vrMicVolDirty = false;
        app.ApplyStreamSettings();
    }
}

}  // namespace

void SetPage(int page) { g_page = std::clamp(page, 0, kPageCount - 1); }

void OnOverlayClosed(App& app) {
    g_disconnectArmedOverlay = -100.f;
    FlushPendingSaves(app);
}

void ToggleMenu(App& app) {
    // Before connecting the panel always stays up, so there's nothing to show or hide.
    if (app.CurrentMode() != Mode::Home && app.CurrentMode() != Mode::Connecting) {
        if (!app.IsVisible("home") && g_page == kGames && Connected(app)) app.RequestGames();
        app.ToggleWindow("home");
        if (!app.IsVisible("home")) FlushPendingSaves(app);
    }
}

void Build(App& app, WindowManager& wm) {
    g_app = &app;
    auto make = [&](const char* id, int w, int h, float widthM, bool resizable,
                    std::function<void(Ui&, const Rect&)> build) {
        Window* win = wm.Create(id, WindowKind::Ui, app.Settings().pinWindowsByDefault);
        if (!win) return static_cast<Window*>(nullptr);
        win->canvasW = w;
        win->canvasH = h;
        win->widthM = widthM;
        win->aspect = w > 0 ? float(h) / float(w) : 1.f;
        win->resizable = resizable;
        win->minWidthM = widthM * 0.6f;
        win->maxWidthM = widthM * 2.5f;
        win->build = std::move(build);
        return win;
    };
    if (Window* home = make("home", 1240, 860, 1.34f, true, BuildMain)) home->visible = true;
    // The keyboard (keyboard/keyboard.h) sizes, draws and points for itself: both hands at once,
    // its own handles, and the clear space around it lets the ray through.
    if (Window* kb = make("keyboard", 1600, 700, 0.6f, true, nullptr)) {
        kb->build = [kb](Ui& ui, const Rect&) {
            if (g_app) g_app->Kb().Build(ui.R(), *kb, ui.Time());
        };
        kb->zoneAt = [](Vec2 p) { return g_app ? g_app->Kb().ZoneAt(p) : HitZone::None; };
        kb->twoHands = true;
        // Its grab bar is a thin strip under the keys: without this, moving the keyboard meant
        // aiming at that strip first, which is what made it need repositioning every time.
        kb->gripDragAnywhere = true;
        kb->showChrome = false;
        kb->idlePollSec = 0.f;  // event/dirty-driven via Keyboard::SyncRedraw
    }
    // 640 (was 600): the frame-generation row (TASK-OPLOGIC-FIX-HMD-2026-11-22 §1.1) added a
    // 38 px row, and the stage list below already ended at the old bottom edge.
    if (Window* stats = make("stats", 380, 756, 0.30f, false, BuildStats)) {
        stats->showChrome = true;
        stats->idlePollSec = 0.25f;  // 4 Hz in Desktop mode, matching VR UpdateStatsLayer
    }
    if (Window* notices = make("notices", 800, 104, 0.68f, false, BuildNotices)) {
        notices->showChrome = false;
        notices->movable = false;
    }
    if (Window* launch = make("launch", 760, 108, 0.65f, false, BuildLaunch)) {
        launch->showChrome = false;
        launch->movable = false;
    }
    make("vr-overlay", 1040, 236, 1.02f, false, BuildVrOverlay);
}

}  // namespace rv::screens

