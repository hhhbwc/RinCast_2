#include "window.h"
#include "window_hit_logic.h"

#include <algorithm>
#include <cstring>
#include <cmath>
#include <unordered_map>

namespace rv {

namespace {

struct ChromeCacheEntry {
    GLuint fboOwner = 0;
    HitZone hover = HitZone::None;
    bool dragging = false;
    float widthM = -1.f;
    bool resizable = false;
    uint32_t themeKey = 0;  // the chrome colours follow the palette, so redraw when it changes
};

uint32_t ChromeThemeKey() {
    const Color& s = theme::kSurface;  // RenderChrome draws with kSurface/kAccent; redraw when palette flips
    const Color& a = theme::kAccent;
    return (uint32_t(s.r * 255.f + 0.5f) << 16) | (uint32_t(a.r * 255.f + 0.5f) << 8) | uint32_t(a.b * 255.f + 0.5f);
}

std::unordered_map<const Window*, ChromeCacheEntry> g_chromeCache;
bool g_faceSteep = false;

}  // namespace

bool UpdateSteepHysteresis(float absY, bool& steep) {
    // Hysteresis deadband [0.25f, 0.40f] (~14.5 deg to ~23.6 deg): enter steep above 0.40f,
    // exit steep below 0.25f so gaze hovering near 14.5 deg does not flip-flop.
    constexpr float kSteepExit = 0.25f;
    constexpr float kSteepEnter = 0.40f;
    if (steep) {
        if (absY < kSteepExit) steep = false;
    } else {
        if (absY > kSteepEnter) steep = true;
    }
    return steep;
}

// One shared "is the user looking steeply up/down" state for every placed panel, so the
// keyboard and the dock cannot disagree inside the deadband and land in two different frames
// (which is what made them overlap and sit at odd angles to each other).
bool& SharedPlaceSteep() {
    static bool steep = false;
    return steep;
}

// The same, for the head's roll: a user lying on their side looks level, so `steep` alone left
// every panel placed against the world's up and its text lying across their view. Kept beside
// SharedPlaceSteep() rather than inside it so the two deadbands stay independent - a gaze can be
// steep with the head upright, and the head can be rolled with the gaze level.
ReclinedState& SharedPlaceReclined() {
    static ReclinedState reclined;
    return reclined;
}

bool UpdateSharedPlaceReclined(float headUpDotWorldUp) {
    SharedPlaceReclined() = UpdateReclinedHysteresis(headUpDotWorldUp, SharedPlaceReclined());
    return SharedPlaceReclined().reclined;
}

bool PlaceUsesHeadFrame() { return PlaceInHeadFrame(SharedPlaceSteep(), SharedPlaceReclined().reclined); }

Pose Window::ChromePose() const {
    // The handle bar sits under the content; for curved windows it follows the
    // chord at the bottom centre.
    const float y = -(HeightM() / 2 + ChromeGapM() + ChromeHeightM() / 2);
    return {pose.orientation, pose.Transform({0, y, 0})};
}

bool WindowManager::Init(UiRenderer* ui, SceneRenderer* scene) {
    m_r = ui;
    m_scene = scene;
    m_ui = std::make_unique<Ui>(*ui);
    g_chromeCache.clear();
    SharedPlaceSteep() = false;
    SharedPlaceReclined() = {};
    g_faceSteep = false;
    return true;
}

Window* WindowManager::Create(const std::string& id, WindowKind kind, bool pinByDefault) {
    if (Window* w = Find(id)) return w;
    auto w = std::make_unique<Window>();
    w->id = id;
    w->kind = kind;
    w->pinnable = kind == WindowKind::Video;
    w->pinned = pinByDefault;
    m_windows.push_back(std::move(w));
    return m_windows.back().get();
}

void WindowManager::FollowAnchorMove(const Window& anchor, const Pose& before) {
    if (!anchor.movementAnchor) return;
    const Pose delta = anchor.pose * before.Inverse();
    for (auto& w : m_windows) {
        if (w.get() == &anchor || w->removed || !w->pinnable || !w->pinned) continue;
        // Include hidden windows so showing one again doesn't break the group layout.
        w->pose = delta * w->pose;
    }
}

Window* WindowManager::Find(const std::string& id) {
    for (auto& w : m_windows)
        if (w->id == id && !w->removed) return w.get();
    return nullptr;
}

// Removal is deferred: a window can be removed from inside another window's content
// (for example the Disconnect button), while the window list is being iterated. The
// window is hidden right away and freed at the start of the next Update().
void WindowManager::Remove(const std::string& id) {
    for (auto& w : m_windows) {
        if (w->id != id || w->removed) continue;
        if (m_drag.window == w.get()) m_drag = {};
        w->removed = true;
        w->visible = false;
        w->appear = 0;
        return;
    }
}

void WindowManager::PurgeRemoved() {
    for (auto it = m_windows.begin(); it != m_windows.end();) {
        if ((*it)->removed) {
            (*it)->rt.Destroy();
            (*it)->chromeRt.Destroy();
            g_chromeCache.erase(it->get());
            m_pointers.erase((*it)->id);
            m_chromeHover.erase((*it)->id);
            if (m_ui) m_ui->DropScope((*it)->id);
            m_order.erase(std::remove(m_order.begin(), m_order.end(), it->get()), m_order.end());
            it = m_windows.erase(it);
        } else {
            ++it;
        }
    }
}

Quat WindowManager::FaceTowards(const Vec3& position, const Vec3& target, const Quat* headOrientation) {
    // Window +Z faces the target, upright while that leaves it readable. A window above or below
    // the head (e.g. a user reclining or lying down) aligns its up vector with the head so text
    // reads naturally without snapping edge-on. The head's own roll counts too: a user lying on
    // their side has a level gaze, so the pitch test alone is false, and a world-up window would
    // face them with its text turned 90 degrees across their view.
    const Vec3 delta = position - target;
    const Vec3 f = Length(delta) > 1e-5f
                       ? Normalize(delta)
                       : (headOrientation ? headOrientation->Rotate({0, 0, -1}) : Vec3{0, 0, -1});
    Vec3 up{0, 1, 0};
    const bool steep = UpdateSteepHysteresis(std::fabs(f.y), g_faceSteep);
    // Do not advance the shared reclined state here: FaceTowards runs once per placed panel, and
    // feeding it a sample from this pose polluted the global the real per-frame feed owns. Read
    // the shared state as the starting point and advance a local copy instead, so a non-reclined
    // caller's pose is unchanged and the global keeps the frame's own decision.
    const bool reclined = headOrientation
                              ? UpdateReclinedHysteresis(HeadUpDotWorldUp(*headOrientation),
                                                         SharedPlaceReclined()).reclined
                              : SharedPlaceReclined().reclined;
    if (PlaceInHeadFrame(steep, reclined))
        up = headOrientation ? headOrientation->Rotate({0, 1, 0}) : Vec3{0, 0, -1};
    if (std::fabs(Dot(f, up)) > 0.99f) {
        up = headOrientation ? headOrientation->Rotate({0, 0, -1}) : Vec3{0, 0, -1};
        if (std::fabs(Dot(f, up)) > 0.99f) up = Vec3{1, 0, 0};
    }
    return LookRotation(f, up);
}

Pose WindowManager::PlaceInFront(const Pose& head, float distance, float yawOffsetDeg, float heightOffset,
                                 float pitchDeg) {
    // Horizontally in front of a user sitting or standing, along the gaze when they recline or
    // lie down looking up/down (hysteresis 0.25f exit / 0.40f enter), so windows land directly in their current view.
    Vec3 fwd = head.Forward();
    const bool steep = UpdateSteepHysteresis(std::fabs(fwd.y), SharedPlaceSteep());
    // Reclined is the other half of that: a head rolled far from upright - lying on a side - with
    // a level gaze, which the pitch test cannot see. Either one places in the head's own frame, so
    // the window lands square to the face (and its text reads the right way up) instead of square
    // to the room. Both hystereses are shared, so the panels cannot disagree about which it is.
    const bool headFrame = PlaceInHeadFrame(steep, UpdateSharedPlaceReclined(HeadUpDotWorldUp(head.orientation)));
    if (!headFrame) fwd.y = 0;
    fwd = Normalize(fwd);
    const Vec3 up = headFrame ? head.orientation.Rotate({0, 1, 0}) : Vec3{0, 1, 0};
    const Quat yaw = Quat::AxisAngle(up, -yawOffsetDeg * kPi / 180.f);
    const Vec3 dir = yaw.Rotate(fwd);
    const float pitch = pitchDeg * kPi / 180.f;
    const Vec3 pos = head.position + dir * (distance * std::cos(pitch)) + up * (heightOffset + distance * std::sin(pitch));
    return {FaceTowards(pos, head.position, &head.orientation), pos};
}

// Ray against a window's content (flat or cylindrical) and chrome.
static bool HitContent(const Window& w, const Vec3& origin, const Vec3& dir, WindowHit& out) {
    const Quat inv = w.pose.orientation.Conjugate();
    const Vec3 o = inv.Rotate(origin - w.pose.position);
    const Vec3 d = inv.Rotate(dir);
    float t = 0, u = 0, v = 0;
    if (!ProjectWindowRayUv(o.x, o.y, o.z, d.x, d.y, d.z, w.widthM, w.HeightM(), w.curveRadius, true, t, u, v))
        return false;
    out.distance = t;
    out.uv = {u, v};
    out.point = origin + dir * t;
    if (w.curveRadius <= 0) {
        out.normal = w.pose.orientation.Rotate({0, 0, 1});
    } else {
        const Vec3 p = o + d * t;
        out.normal = w.pose.orientation.Rotate(Normalize(Vec3{-p.x, 0, w.curveRadius - p.z}));
    }
    return true;
}

// Content UV under a ray even when the ray misses the pane, so a captured pointer keeps
// tracking past the window edge while the trigger is held.
static bool ProjectContentUv(const Window& w, const Vec3& origin, const Vec3& dir, Vec2& uv) {
    const Quat inv = w.pose.orientation.Conjugate();
    const Vec3 o = inv.Rotate(origin - w.pose.position);
    const Vec3 d = inv.Rotate(dir);
    float t = 0, u = 0, v = 0;
    if (!ProjectWindowRayUv(o.x, o.y, o.z, d.x, d.y, d.z, w.widthM, w.HeightM(), w.curveRadius, false, t, u, v))
        return false;
    if (!std::isfinite(u) || !std::isfinite(v)) return false;
    uv = {u, v};
    return true;
}

WindowHit WindowManager::Raycast(const Vec3& origin, const Vec3& dir) {
    WindowHit best;
    for (auto& wp : m_windows) {
        Window& w = *wp;
        if (!w.visible || w.appear < 0.05f) continue;
        WindowHit h;
        if (HitContent(w, origin, dir, h) && h.distance < best.distance) {
            h.window = &w;
            h.zone = w.zoneAt ? w.zoneAt({h.uv.x * w.canvasW, h.uv.y * w.canvasH}) : HitZone::Content;
            if (h.zone != HitZone::None) best = h;
        }
        if (w.showChrome && (w.movable || w.resizable) && w.widthM > 1e-4f) {
            const Pose cp = w.ChromePose();
            Vec2 local;
            const float t = RayRect(origin, dir, cp, w.widthM / 2, w.ChromeHeightM() / 2, &local);
            if (t > 0 && t < best.distance) {
                const float u = local.x / w.widthM + 0.5f;
                HitZone zone = HitZone::None;
                const float handleHalf = std::min(0.16f, 0.12f / std::max(w.widthM, 0.3f)) + 0.06f;
                // Keep corner resize targets at least ~8 cm wide on smaller resizable windows without crowding the handle.
                const float resizeSpan = std::clamp(0.08f / std::max(w.widthM, 0.35f), 0.10f, 0.20f);
                if (w.pinnable && u >= 0.73f && u <= 0.87f) zone = HitZone::Pin;
                else if (w.movable && std::fabs(u - 0.5f) < handleHalf) zone = HitZone::Handle;
                else if (w.resizable && u < resizeSpan) zone = HitZone::ResizeLeft;
                else if (w.resizable && u > 1.f - resizeSpan) zone = HitZone::ResizeRight;
                if (zone != HitZone::None) {
                    best.window = &w;
                    best.zone = zone;
                    best.distance = t;
                    best.uv = {u, 0.5f};
                    best.point = origin + dir * t;
                    best.normal = cp.orientation.Rotate({0, 0, 1});
                }
            }
        }
    }
    return best;
}

void WindowManager::Update(const HandRay hands[2], const Pose& head, float dt, float time, WindowHit hits[2]) {
    PurgeRemoved();
    // Keep the shared posture state current for anything that places or turns a window this frame
    // without being handed a head pose to feed it. Idempotent, so the placements that do have the
    // head advance it themselves and cannot disagree with this.
    UpdateSharedPlaceReclined(HeadUpDotWorldUp(head.orientation));
    for (int h = 0; h < 2; h++) hits[h] = hands[h].valid ? Raycast(hands[h].origin, hands[h].dir) : WindowHit{};

    // Visibility is immediate: hiding a menu over the streamed desktop used to fade and shrink it
    // while switching from its sharp compositor layer to a translucent eye-buffer panel, which
    // showed as a ghostly fade-out over the desktop. Menu/keyboard show/hide should snap cleanly.
    for (auto& w : m_windows) w->appear = w->visible ? 1.f : 0.f;

    // ---- dragging (move / resize) ----
    if (m_drag.window) {
        const HandRay& r = hands[m_drag.hand];
        Window& w = *m_drag.window;
        if (!r.valid || !r.gripDown || !w.visible) {
            m_drag = {};
        } else if (m_drag.zone == HitZone::Handle) {
            const float absPush = std::fabs(r.push);
            const float absResize = std::fabs(r.resize);
            if (absPush >= absResize && absPush > 0.15f) {
                m_drag.distance = std::clamp(m_drag.distance + r.push * dt * 1.6f, kDesktopLayoutDistMinM, kDesktopLayoutDistMaxM);
            } else if (w.resizable && absResize > absPush && absResize > 0.20f) {
                const float factor = std::exp(r.resize * dt * 1.1f);
                w.widthM = std::clamp(w.widthM * factor, w.minWidthM, w.maxWidthM);
            }
            // Pushing a window away and resizing it are both continuous, which leaves the hands
            // nothing to feel. Crossing a grid line pulses the controller once, so the drag has
            // steps in it while still landing anywhere between them (ui/window_detent_logic.h).
            // Two calls, not one `||`: each has to advance its own carried index even when the
            // other one is what pulsed.
            const bool distanceDetent = DetentCrossed(m_drag.distance, kDetentDistanceStepM, m_drag.detentDistance);
            const bool widthDetent = DetentCrossed(w.widthM, kDetentWidthStepM, m_drag.detentWidth);
            if (distanceDetent || widthDetent) {
                m_hapticPending = true;
                m_hapticHand = m_drag.hand;
            }
            const Vec3 grab = r.origin + r.dir * m_drag.distance;
            // Windows always turn to face the head while dragged; only the keyboard's tilt
            // handle adds roll on top (the controller's own rotation does not rotate windows).
            const Pose before = w.pose;
            const Quat rolled = Quat::AxisAngle({0, 0, 1}, w.roll);
            const Quat facing = FaceTowards(grab, head.position, &head.orientation) * rolled;
            const Vec3 target = grab + facing.Rotate(m_drag.offsetLocal);
            w.pose.position = Damp(w.pose.position, target, 22.f, dt);
            w.pose.orientation =
                Slerp(w.pose.orientation, FaceTowards(w.pose.position, head.position, &head.orientation) * rolled,
                      Clamp01(dt * 18.f));
            FollowAnchorMove(w, before);
        } else if (m_drag.zone == HitZone::Tilt) {
            // Like a steering wheel, still facing you: the corner held follows the ray. Within 3
            // degrees of level it snaps level (the keyboard's tilt handle).
            const Quat level = w.pose.orientation * Quat::AxisAngle({0, 0, 1}, -w.roll);
            const Vec3 n = level.Rotate({0, 0, 1});
            const float denom = Dot(r.dir, n);
            if (std::fabs(denom) > 1e-5f) {
                const float t = Dot(w.pose.position - r.origin, n) / denom;
                if (t > 0.f) {
                    const Vec3 p = r.origin + r.dir * t;
                    const Vec3 local = level.Conjugate().Rotate(p - w.pose.position);
                    if (std::hypot(local.x, local.y) >= 0.03f) {
                        const float delta = std::remainder(std::atan2(local.y, local.x) - m_drag.angle0, 2 * kPi);
                        const float a = std::clamp(m_drag.roll0 + delta, -1.4f, 1.4f);
                        w.roll = std::fabs(a) < 3 * kPi / 180 ? 0.f : a;
                        w.pose.orientation = level * Quat::AxisAngle({0, 0, 1}, w.roll);
                    }
                }
            }
        } else {
            // Resize: measure the pointer's horizontal distance from the window centre on its plane.
            const Vec3 n = w.pose.orientation.Rotate({0, 0, 1});
            const float denom = Dot(r.dir, n);
            if (std::fabs(denom) > 1e-5f) {
                const float t = Dot(w.pose.position - r.origin, n) / denom;
                if (t > 0.f) {
                    const Vec3 p = r.origin + r.dir * t;
                    const Vec3 local = w.pose.orientation.Conjugate().Rotate(p - w.pose.position);
                    const float sign = (m_drag.zone == HitZone::ResizeLeft) ? -1.f : 1.f;
                    const float span = std::max(0.f, local.x * sign);
                    const float width = std::clamp(m_drag.startWidth * span / m_drag.startSpan, w.minWidthM, w.maxWidthM);
                    // Keep the top edge in place while growing (feels natural, like the Quest shell).
                    const float oldH = w.HeightM();
                    w.widthM = Damp(w.widthM, width, 25.f, dt);
                    w.pose.position = w.pose.position + w.pose.orientation.Rotate({0, (oldH - w.HeightM()) / 2, 0});
                    // The same grid the handle's stick resize pulses on, so dragging an edge and
                    // pushing the stick feel alike.
                    if (DetentCrossed(w.widthM, kDetentWidthStepM, m_drag.detentWidth)) {
                        m_hapticPending = true;
                        m_hapticHand = m_drag.hand;
                    }
                }
            }
        }
    } else {
        for (int h = 0; h < 2; h++) {
            const WindowHit& hit = hits[h];
            if (hit.window && hands[h].triggerPressed && hit.zone == HitZone::Pin && hit.window->pinnable) {
                hit.window->pinned = !hit.window->pinned;
                m_hapticPending = true;
                m_hapticHand = h;
                break;
            }
            if (!hit.window || !hands[h].gripPressed) continue;
            Window& w = *hit.window;
            HitZone dragZone = hit.zone;
            if (dragZone == HitZone::Pin) continue;  // pin is a trigger toggle, not a drag
            // A grip press on the content moves the window instead of needing its handle bar.
            // Two cases: a window that opts in (the keyboard - its grab bar is a thin strip
            // under the keys), and any controller-ray window without its own two-hand pointing.
            // A hand ray never starts a move from the content: pinching there is a click.
            const bool anywhere = w.gripDragAnywhere && w.movable;
            if (dragZone == HitZone::Content && (anywhere || (!hands[h].isHand && w.movable && !w.twoHands))) {
                dragZone = HitZone::Handle;
            }
            if (dragZone == HitZone::Handle || dragZone == HitZone::ResizeLeft || dragZone == HitZone::ResizeRight ||
                dragZone == HitZone::Tilt) {
                m_drag.window = &w;
                m_drag.hand = h;
                m_drag.zone = dragZone;
                m_drag.distance = hit.distance;
                m_drag.offsetLocal = w.pose.orientation.Conjugate().Rotate(w.pose.position - hit.point);
                m_drag.startWidth = w.widthM;
                const Vec3 local = w.pose.orientation.Conjugate().Rotate(hit.point - w.pose.position);
                m_drag.startSpan = std::max(0.05f, std::fabs(local.x));
                const Vec3 level = Quat::AxisAngle({0, 0, 1}, w.roll).Rotate(local);
                m_drag.angle0 = std::atan2(level.y, level.x);
                m_drag.roll0 = w.roll;
                // Seed both detent grids from where the drag starts, so the grab below is the only
                // pulse until a grid line is actually crossed.
                m_drag.detentDistance = DetentIndex(hit.distance, kDetentDistanceStepM);
                m_drag.detentWidth = DetentIndex(w.widthM, kDetentWidthStepM);
                m_hapticPending = true;
                m_hapticHand = h;
                break;
            }
        }
    }

    // ---- pointer routing to UI windows ----
    m_pointers.clear();
    // A press is a click when it's let go, so the hand that pressed keeps the pointer until then,
    // wherever the other hand points. Otherwise, on the frame one hand lets go, the other one
    // could take over, and the press was lost (typing with one hand while the other pointed at
    // another key).
    const auto onUi = [&](int h) {
        return hits[h].window && hits[h].zone == HitZone::Content && hits[h].window->kind == WindowKind::Ui &&
               !hits[h].window->twoHands;
    };
    if (m_pressHand >= 0 && !hands[m_pressHand].triggerDown && !hands[m_pressHand].triggerReleased) {
        m_pressHand = -1;
        m_pressWindowId.clear();
    }
    int primary = -1;
    if (m_pressHand >= 0) {
        if (onUi(m_pressHand)) primary = m_pressHand;  // off every window: the release below still reaches it
    } else {
        for (int h = 1; h >= 0; h--) {  // right hand wins ties
            const bool primaryActive = primary >= 0 && (hands[primary].triggerDown || hands[primary].triggerPressed);
            if (onUi(h) && (primary < 0 || (!primaryActive && (hands[h].triggerDown || hands[h].triggerPressed))))
                primary = h;
        }
    }
    const int deliveredPrimary = (primary >= 0 && !m_drag.window) ? primary : -1;
    if (m_pressHand < 0 && deliveredPrimary >= 0 && hands[deliveredPrimary].triggerPressed) {
        m_pressHand = deliveredPrimary;
        const WindowHit& hit = hits[deliveredPrimary];
        m_pressWindowId = hit.window->id;
        m_pressPos = {hit.uv.x * hit.window->canvasW, hit.uv.y * hit.window->canvasH};
    }
    // A held press stays with the window that captured it: sliding the ray off the pane keeps
    // feeding that window a pointer projected onto the pane (no clamping), so slider and
    // scrollbar drags survive leaving the window and the release still lands there.
    bool delivered = false;
    if (m_pressHand >= 0 && !m_pressWindowId.empty() && !m_drag.window) {
        Window* pressWin = nullptr;
        for (auto& w : m_windows)
            if (w->id == m_pressWindowId) pressWin = w.get();
        if (!pressWin || pressWin->removed || pressWin->kind != WindowKind::Ui || pressWin->twoHands || !pressWin->visible) {
            // The press already belonged to a UI window that closed or hid before the trigger came
            // up (e.g. a panel that closes on press). Keep m_pressHand until the release so that
            // press cannot fall through and click a monitor or another window; only the window id
            // is dropped, and the release / tracking-loss cleanup below clears m_pressHand.
            m_pressWindowId.clear();
            pressWin = nullptr;
        }
        if (pressWin) {
            Window& w = *pressWin;
            const int h = m_pressHand;
            const bool stillOn = onUi(h) && hits[h].window == &w;
            Vec2 uv{};
            bool haveUv = false;
            if (stillOn) {
                uv = hits[h].uv;
                haveUv = true;
            } else if (hands[h].valid) {
                haveUv = ProjectContentUv(w, hands[h].origin, hands[h].dir, uv);
            }
            if (haveUv && std::isfinite(uv.x) && std::isfinite(uv.y) && std::fabs(uv.x) < 64.f && std::fabs(uv.y) < 64.f)
                m_pressPos = {uv.x * w.canvasW, uv.y * w.canvasH};
            const bool handValid = hands[h].valid;
            PointerState p;
            p.hovering = handValid && stillOn;
            p.pos = handValid ? m_pressPos : Vec2{-1e6f, -1e6f};
            p.down = handValid && hands[h].triggerDown;
            p.pressed = handValid && hands[h].triggerPressed;
            p.released = hands[h].triggerReleased || !handValid;
            p.scroll = handValid ? -hands[h].scroll * 900.f * dt : 0.f;
            m_pointers[w.id] = p;
            m_hapticHand = h;
            delivered = true;
        }
    }
    if (!delivered && deliveredPrimary >= 0) {
        const WindowHit& hit = hits[deliveredPrimary];
        Window& w = *hit.window;
        PointerState p;
        p.hovering = true;
        p.pos = {hit.uv.x * w.canvasW, hit.uv.y * w.canvasH};
        p.down = hands[deliveredPrimary].triggerDown;
        p.pressed = hands[deliveredPrimary].triggerPressed;
        p.released = hands[deliveredPrimary].triggerReleased;
        p.scroll = -hands[deliveredPrimary].scroll * 900.f * dt;
        m_pointers[w.id] = p;
        m_hapticHand = deliveredPrimary;
    }
    // Releases must reach the window that captured the press even if the ray left it or a drag took over.
    for (int h = 0; h < 2; h++) {
        if (hands[h].triggerReleased && deliveredPrimary != h && (m_pressHand < 0 || m_pressHand == h)) {
            for (auto& w : m_windows)
                if (w->kind == WindowKind::Ui && !w->twoHands && !m_pointers.count(w->id)) {
                    PointerState p;
                    p.pos = {-1e6f, -1e6f};
                    p.released = true;
                    m_pointers[w->id] = p;
                }
        }
    }
    // The press ends with its release event (or tracking loss), so the next press may land elsewhere.
    if (m_pressHand >= 0 && (hands[m_pressHand].triggerReleased || !hands[m_pressHand].valid)) {
        m_pressHand = -1;
        m_pressWindowId.clear();
    }
    // Windows that point for themselves get both hands, wherever they point: a press is theirs
    // until it's let go. "Takes a press" means the press must have STARTED on this window, not
    // merely that a trigger is down somewhere: a visible keyboard used to mark both hands as
    // down whenever their triggers were held, and IsHandCapturedByUi() then told desktop mouse
    // routing the keyboard owned the hand, so clicking a streamed desktop window stopped working
    // for as long as the keyboard was on screen.
    for (auto& w : m_windows) {
        if (!w->twoHands) continue;
        for (int h = 0; h < 2; h++) {
            PointerState& p = w->hands[h];
            const bool over = !m_drag.window && hits[h].window == w.get() && hits[h].zone == HitZone::Content;
            const bool valid = hands[h].valid;
            p.hovering = over;
            if (over) p.pos = {hits[h].uv.x * w->canvasW, hits[h].uv.y * w->canvasH};
            const bool wasDown = p.down;
            p.pressed = over && valid && hands[h].triggerPressed;
            // Press is owned from a press that started over this canvas, and stays owned while the
            // trigger is held even if the ray slides off it; a press started elsewhere (a desktop
            // monitor) never becomes the keyboard's just because the ray crosses it on the way.
            p.down = p.pressed || (wasDown && valid && hands[h].triggerDown);
            p.released = valid ? ((wasDown || p.pressed) && hands[h].triggerReleased) : wasDown;
            p.scroll = 0;
        }
    }
    // Chrome hover (for highlighting). Suppress off-hand chrome hover on other windows during an active drag.
    for (auto& w : m_windows) {
        HitZone hover = HitZone::None;
        int hoverHand = -1;
        if (m_drag.window == w.get()) {
            hover = m_drag.zone;
            hoverHand = m_drag.hand;
        } else if (!m_drag.window) {
            for (int h = 0; h < 2; h++)
                if (hits[h].window == w.get() && hits[h].zone != HitZone::Content) {
                    hover = hits[h].zone;
                    hoverHand = h;
                }
        }
        if (m_chromeHover[w->id] != hover) {
            m_chromeHover[w->id] = hover;
            if (hover != HitZone::None) {
                m_hapticPending = true;
                if (hoverHand >= 0) m_hapticHand = hoverHand;
            }
        }
    }
    (void)time;
}

bool WindowManager::IsHandCapturedByUi(int h) const {
    if (h < 0 || h >= 2) return false;
    if (m_pressHand == h) return true;
    for (const auto& w : m_windows) {
        // No visible check: the keyboard runs its twoHands loop even while hidden, so `down` is
        // true only while a press that started on it is still held. A keyboard key that hides the
        // keyboard on press (the close button) must not turn the rest of that same trigger press
        // into a desktop click behind it; the release clears `down` and the capture ends.
        if (w && !w->removed && w->twoHands && w->hands[h].down) return true;
    }
    return false;
}

void WindowManager::RenderChrome(Window& w, HitZone hover, bool dragging) {
    if (w.widthM <= 1e-4f) return;
    const int cw = 600, ch = 60;
    if (!w.chromeRt.fbo && !w.chromeRt.Create(cw, ch, GL_SRGB8_ALPHA8, false, true)) return;
    glBindFramebuffer(GL_FRAMEBUFFER, w.chromeRt.fbo);
    glViewport(0, 0, cw, ch);
    glClearColor(0, 0, 0, 0);
    glClear(GL_COLOR_BUFFER_BIT);
    m_r->Begin(cw, ch);
    // Fixed physical size for the handle regardless of window width.
    const float pxPerM = cw / w.widthM;
    const float baseHandleW = std::min(cw * 0.5f, 0.16f * pxPerM);
    const bool light = theme::kPanel.r > 0.5f;
    const bool handleHot = hover == HitZone::Handle;
    const bool handleDrag = dragging && handleHot;
    const Color chromeFill = theme::kSurface;
    const Color chromeBorder = theme::kEdge;
    // Floats on transparent 3D space (dark Void or bright Passthrough): paper fill + edge border stays readable on both.
    const float pillH = handleDrag ? 16.f : handleHot ? 14.f : 12.f;
    const float pillW = handleDrag ? std::min(cw * 0.56f, baseHandleW + 16.f)
                                   : handleHot ? std::min(cw * 0.54f, baseHandleW + 8.f) : baseHandleW;
    const Rect pill{cw / 2.f - pillW / 2.f, ch / 2.f - pillH / 2.f, pillW, pillH};
    if (handleHot) {
        m_r->RectFill(pill.Inset(-4.f), theme::kAccent.WithAlpha(handleDrag ? 0.34f : 0.22f), pillH * 0.5f + 4.f);
    } else if (light) {
        m_r->Shadow({pill.x, pill.y + 2.f, pill.w, pill.h}, pillH * 0.5f, 7.f, Color::Hex(0x132030, 0.22f));
    }
    const Color pillFill = handleDrag ? theme::kAccentHover : handleHot ? theme::kAccent : chromeFill.WithAlpha(0.92f);
    const Color pillEdge = handleDrag ? theme::kOnAccent.WithAlpha(0.75f) : handleHot ? theme::kAccent : chromeBorder;
    m_r->RectBorder(pill, pillFill, pillH * 0.5f, pillEdge, handleHot ? 2.f : 1.8f);
    if (w.resizable) {  // always there, so it can be found: softer until pointed at
        const float a = hover == HitZone::None ? 0.72f : 0.94f;
        auto drawCorner = [&](bool isLeft, bool hot, bool drag) {
            const float thick = drag ? 10.f : hot ? 9.f : 8.f;
            const float armW = std::min(52.f, 0.055f * pxPerM) + (hot ? 4.f : 0.f);
            const float armH = std::min(34.f, armW * 0.62f);
            const float xEdge = isLeft ? 8.f : (cw - 8.f - armW);
            const float xVert = isLeft ? 8.f : (cw - 8.f - thick);
            const float yTop = 6.f;
            const Rect hBar{xEdge, yTop, armW, thick};
            const Rect vBar{xVert, yTop, thick, armH};
            if (hot) {
                const Color halo = theme::kAccent.WithAlpha(drag ? 0.34f : 0.22f);
                m_r->RectFill(hBar.Inset(-3.f), halo, 5.f);
                m_r->RectFill(vBar.Inset(-3.f), halo, 5.f);
            } else if (light) {
                const Color sh = Color::Hex(0x132030, 0.18f);
                m_r->Shadow({hBar.x, hBar.y + 1.5f, hBar.w, hBar.h}, 4.f, 5.f, sh);
                m_r->Shadow({vBar.x, vBar.y + 1.5f, vBar.w, vBar.h}, 4.f, 5.f, sh);
            }
            const Color fill = drag ? theme::kAccentHover : hot ? theme::kAccent : chromeFill.WithAlpha(a);
            const Color edge = drag ? theme::kOnAccent.WithAlpha(0.75f) : hot ? theme::kAccent : chromeBorder.WithAlpha(a);
            // Draw outer border silhouette then non-overlapping inner fill so the L-corner has no internal seam.
            m_r->RectFill(hBar, edge, 4.f);
            m_r->RectFill(vBar, edge, 4.f);
            m_r->RectFill(hBar.Inset(1.5f), fill, 2.5f);
            if (armH > thick) {
                m_r->RectFill({xVert + 1.5f, yTop + thick - 1.5f, thick - 3.f, armH - thick}, fill, 2.f);
            }
        };
        const bool leftHot = hover == HitZone::ResizeLeft;
        const bool rightHot = hover == HitZone::ResizeRight;
        drawCorner(true, leftHot, dragging && leftHot);
        drawCorner(false, rightHot, dragging && rightHot);
    }
    if (w.pinnable) {
        const bool hot = hover == HitZone::Pin;
        const Color pinColor = w.pinned ? theme::kAccent : chromeFill.WithAlpha(hot ? 1.f : 0.72f);
        if (hot || w.pinned)
            m_r->RectFill({cw * 0.73f, 4, cw * 0.14f, ch - 8.f}, theme::kAccent.WithAlpha(hot ? 0.28f : 0.18f), 8);
        m_r->Icon("push_pin", cw * 0.8f, ch / 2.f, 34, pinColor);
    }
    m_r->End();
    glBindTexture(GL_TEXTURE_2D, w.chromeRt.color.id);
    glGenerateMipmap(GL_TEXTURE_2D);
}

void WindowManager::RenderCanvases(float dt, float time) {
    for (size_t i = 0; i < m_windows.size(); ++i) {
        Window& w = *m_windows[i];
        if (w.appear < 0.01f && !w.visible) continue;
        if (w.canvasLayer) continue;
        if (w.showChrome) {
            const HitZone hover = m_chromeHover[w.id];
            const bool dragging = m_drag.window == &w;
            const uint32_t themeKey = ChromeThemeKey();
            auto& cache = g_chromeCache[&w];
            if (!w.chromeRt.fbo || cache.fboOwner != w.chromeRt.fbo || cache.hover != hover ||
                cache.dragging != dragging || cache.themeKey != themeKey ||
                std::fabs(cache.widthM - w.widthM) > 1e-4f || cache.resizable != w.resizable) {
                RenderChrome(w, hover, dragging);
                if (w.chromeRt.fbo) {
                    cache.fboOwner = w.chromeRt.fbo;
                    cache.hover = hover;
                    cache.dragging = dragging;
                    cache.widthM = w.widthM;
                    cache.resizable = w.resizable;
                    cache.themeKey = themeKey;
                }
            }
        }
        w.canvasRedrawn = false;
        if (w.kind != WindowKind::Ui || !w.build) continue;
        const int rw = std::max(2, (int(w.canvasW * w.rtScale + 0.5f) + 1) & ~1);
        const int rh = std::max(2, (int(w.canvasH * w.rtScale + 0.5f) + 1) & ~1);
        const bool resized = w.rt.color.width != rw || w.rt.color.height != rh;
        // Drawn every frame only while it can change from one to the next: pointed at (hover,
        // clicks, scrolling, typing), a moment after, while something on it animates (needsRedraw
        // from the last drawing) and while it fades in or out. Otherwise ten times a second, soon
        // enough for news from the PC. All of them every frame, supersampled and mipmapped, kept
        // the GPU busy for nothing.
        const PointerState p = m_pointers.count(w.id) ? m_pointers[w.id] : PointerState{};
        const auto toSample = [](const PointerState& s) {
            return PointerSample{s.hovering, s.pos.x, s.pos.y, s.down, s.pressed, s.released, s.scroll};
        };
        // Stationary hover jitter (< 0.5 px, no button/scroll/hover-edge change) does not keep
        // the canvas in lively 72-120 Hz redraws; evaluate both hands without short-circuiting so
        // each hand tracks its own anchor independently.
        bool pointed = UpdatePointerActivity(w.lastPtrActivity, toSample(p));
        if (w.twoHands) {
            const bool h0 = UpdatePointerActivity(w.lastHandActivity[0], toSample(w.hands[0]));
            const bool h1 = UpdatePointerActivity(w.lastHandActivity[1], toSample(w.hands[1]));
            pointed = pointed || h0 || h1;
        }
        if (pointed) w.lastPointedTime = time;
        w.pendingDt += dt;
        if (!ShouldRedrawCanvas(resized, w.needsRedraw, time, w.lastPointedTime,
                                w.lastRedrawTime, w.appear, w.visible, w.idlePollSec))
            continue;
        const float drawDt = std::min(w.pendingDt, 0.25f);
        w.pendingDt = 0;
        w.lastRedrawTime = time;
        w.needsRedraw = false;
        w.canvasRedrawn = true;
        if (resized && !w.rt.Create(rw, rh, GL_SRGB8_ALPHA8, false, true)) {
            w.canvasRedrawn = false;
            continue;
        }
        if (!w.rt.fbo) {
            w.canvasRedrawn = false;
            continue;
        }
        glBindFramebuffer(GL_FRAMEBUFFER, w.rt.fbo);
        glClearColor(0, 0, 0, 0);
        glViewport(0, 0, rw, rh);
        glClear(GL_COLOR_BUFFER_BIT);
        // Widgets work in logical px; the renderer supersamples by rtScale.
        m_r->Begin(rw, rh, w.rtScale);
        m_ui->Begin(w.id, p, drawDt, time);
        w.build(*m_ui, Rect{0, 0, float(w.canvasW), float(w.canvasH)});
        m_ui->End();
        w.needsRedraw = m_ui->WantsRedraw();  // a spinner, a highlight still fading
        m_r->End();
        glBindTexture(GL_TEXTURE_2D, w.rt.color.id);
        glGenerateMipmap(GL_TEXTURE_2D);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void WindowManager::RenderCanvasTo(Window& w, GLuint fbo, int width, int height, float dt, float time) {
    if (w.kind != WindowKind::Ui || !w.build || w.canvasW <= 0 || w.canvasH <= 0 || width <= 0 || height <= 0) return;
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glClearColor(0, 0, 0, 0);
    glViewport(0, 0, width, height);
    glClear(GL_COLOR_BUFFER_BIT);
    m_r->Begin(width, height, float(width) / float(w.canvasW));
    m_ui->Begin(w.id, PointerState{}, dt, time);
    w.build(*m_ui, Rect{0, 0, float(w.canvasW), float(w.canvasH)});
    m_ui->End();
    m_r->End();
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

void WindowManager::SortForDrawing(const Vec3& head) {
    // Keep last frame's visible order in place (PurgeRemoved already removes deleted pointers),
    // then append newly visible windows without per-frame heap allocations.
    m_order.erase(std::remove_if(m_order.begin(), m_order.end(),
                                 [](Window* w) { return !w || w->removed || !w->visible || w->appear <= 0.01f; }),
                  m_order.end());
    for (auto& w : m_windows)
        if (!w->removed && w->visible && w->appear > 0.01f && std::find(m_order.begin(), m_order.end(), w.get()) == m_order.end())
            m_order.push_back(w.get());
    const size_t count = m_order.size();
    constexpr size_t kStackDistCap = 32;
    float stackDist[kStackDistCap];
    std::vector<float> heapDist;
    float* dist = stackDist;
    if (count > kStackDistCap) {
        heapDist.resize(count);
        dist = heapDist.data();
    }
    for (size_t i = 0; i < count; i++) dist[i] = Length(m_order[i]->pose.position - head);
    // Swaps neighbours only when the later one is farther by more than a margin; a handful of
    // windows, so a bubble sort.
    constexpr float kMargin = 0.02f;
    for (bool swapped = true; swapped;) {
        swapped = false;
        for (size_t i = 0; i + 1 < count; i++) {
            if (dist[i + 1] > dist[i] + kMargin) {
                std::swap(m_order[i], m_order[i + 1]);
                std::swap(dist[i], dist[i + 1]);
                swapped = true;
            }
        }
    }
}

void WindowManager::Draw(SceneRenderer& scene) {
    for (Window* w : m_order) {
        if (w->canvasLayer) continue;
        PanelDraw p;
        p.pose = w->pose;
        p.width = w->widthM;
        p.height = w->HeightM();
        p.radiusM = w->curveRadius;
        p.opacity = w->appear;
        if (w->kind == WindowKind::Ui) {
            if (!w->layerOverlay) {
                p.texture = w->rt.color.id;
                p.cornerRadius = 0;  // the canvas draws its own rounded background
                // Shown by a compositor layer (App::UpdateUiLayers): make room for it.
                p.holePunch = p.holeFromAlpha = w->layerBacked;
                scene.Panel(p);
            }
        } else {
            p.cornerRadius = 0.012f * w->widthM / 1.2f + 0.004f;
            if (w->layerBacked && w->appear > 0.98f) {
                p.holePunch = true;
                scene.Panel(p);
            } else if (w->videoReady) {
                p.source = PanelSource::External;
                p.texture = w->videoTexture;
                std::memcpy(p.crop, w->videoCrop, sizeof(p.crop));
                scene.Panel(p);
            } else {
                // Placeholder while the first frame arrives.
                p.texture = 0;
                p.brightness = 0;
                p.source = PanelSource::Texture2D;
                scene.Panel(p);
            }
        }
        if (w->showChrome && w->chromeRt.fbo && (w->movable || w->resizable)) {
            PanelDraw c;
            c.pose = w->ChromePose();
            c.width = w->widthM;
            c.height = w->ChromeHeightM();
            c.texture = w->chromeRt.color.id;
            c.opacity = w->appear;
            scene.Panel(c);
        }
    }
    // What's drawn next (lasers, cursors) lies on the windows and mustn't fight them for depth.
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
}

}  // namespace rv
