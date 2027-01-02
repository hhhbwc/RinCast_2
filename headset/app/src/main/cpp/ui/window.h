// Floating, movable, resizable windows in 3D.
#pragma once

#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "../gfx/gl.h"
#include "../gfx/scene.h"
#include "../app/desktop_layout_logic.h"
#include "posture_logic.h"
#include "ui.h"
#include "window_detent_logic.h"
#include "window_redraw_logic.h"

namespace rv {

enum class WindowKind { Ui, Video };
enum class HitZone { None, Content, Handle, ResizeLeft, ResizeRight, Close, Tilt, Pin };

struct Window {
    std::string id;
    std::string title;
    WindowKind kind = WindowKind::Ui;
    bool visible = false;
    float baseWidthM = 0;  // before the interface size setting
    float appear = 0;           // 1 while visible, 0 while hidden (visibility is immediate, no fade)
    Pose pose;                  // centre of the content area
    float widthM = 1.0f;        // content width in meters
    float aspect = 0.75f;       // content height / width
    float minWidthM = kDesktopLayoutWidthMinM, maxWidthM = kDesktopLayoutWidthMaxM;
    float curveRadius = 0;      // meters, 0 = flat
    bool movable = true;
    bool resizable = true;
    bool showChrome = true;     // handle bar under the window
    bool pinnable = false;
    bool pinned = false;        // follows the desktop menu bar; still independently movable
    bool movementAnchor = false; // the desktop menu bar
    bool layerBacked = false;   // content shown by a compositor layer (hole punched)
    bool layerOverlay = false;  // compositor overlay above the projection layer (skip eye draw & holePunch)
    bool canvasLayer = false;   // UI drawn by the app into a compositor layer of its own, not the eye images
    bool removed = false;       // Remove() was called; freed at the next Update()
    // A window that does its own pointing (the keyboard): it gets both hands every frame, so one
    // can hold Shift while the other types, and says what each part of its canvas is. None lets
    // the ray through; Handle, ResizeRight and Tilt move, size and turn it like its chrome would.
    bool twoHands = false;
    // A grip press anywhere on its content starts a move, not just on its handle bar. The
    // keyboard needs this: its grab bar is a thin strip under the keys, and having to aim at
    // it first made the keyboard unusable without repositioning. twoHands is unaffected - it
    // only widens where a drag may START, while both hands' triggers still reach the keys.
    bool gripDragAnywhere = false;
    PointerState hands[2];
    std::function<HitZone(Vec2 canvasPx)> zoneAt;
    float roll = 0;             // radians, turned around the way it faces (the keyboard's tilt handle)

    // UI content (kind == Ui)
    int canvasW = 900, canvasH = 680;
    float rtScale = 1.6f;
    std::function<void(Ui&, const Rect&)> build;
    RenderTarget rt;
    RenderTarget chromeRt;
    bool needsRedraw = true;
    uint64_t lastHash = 0;
    // When the canvas was last drawn and pointed at (WindowManager::RenderCanvases), the time
    // since that its next drawing animates by, and whether it was drawn this frame.
    float lastRedrawTime = -1e9f, lastPointedTime = -1e9f, pendingDt = 0;
    float idlePollSec = 0.1f;  // <= 0 disables periodic idle polling (event/dirty-driven only)
    PointerActivityState lastPtrActivity;
    PointerActivityState lastHandActivity[2];
    bool canvasRedrawn = false;
    bool layerCurrent = false;  // its compositor layer already shows the canvas, fully faded in

    // Video content (kind == Video)
    GLuint videoTexture = 0;
    float videoCrop[4] = {0, 0, 1, 1};  // visible part of the decoder buffer
    bool videoReady = false;

    float HeightM() const { return widthM * aspect; }
    float ChromeGapM() const { return std::max(0.022f, widthM * 0.025f); }
    float ChromeHeightM() const { return std::max(0.045f, widthM * 0.05f); }
    Pose ChromePose() const;
};

struct WindowHit {
    Window* window = nullptr;
    HitZone zone = HitZone::None;
    float distance = 1e9f;
    Vec2 uv;          // content uv (0..1, top-left origin)
    Vec3 point;       // world hit
    Vec3 normal;
};

// "Is the user looking steeply up/down" with a hysteresis deadband [0.25, 0.40] on |forward.y|,
// so a gaze hovering near 14.5 degrees does not flip-flop between the two placements.
bool UpdateSteepHysteresis(float absY, bool& steep);
// The one shared state every placed panel reads (dock, home, keyboard). Without sharing, the
// keyboard and the dock could sit on opposite sides of the deadband and land in two different
// frames - which showed up as them overlapping and facing each other at odd angles.
bool& SharedPlaceSteep();

// The roll half of the same decision, from ui/posture_logic.h. `steep` only looks at the gaze
// pitch, so a user lying on their side - gaze level, head rolled 90 degrees - used to be placed
// with the world's up and got panels whose text lay across their field of view. Everything that
// places a window reads this one copy, so the keyboard and the panels cannot sit on opposite
// sides of the [kReclinedEnterDot, kReclinedExitDot] deadband and land in two different frames.
ReclinedState& SharedPlaceReclined();
// cos of the angle between the head's up and the world's up, which is the sample the reclined
// hysteresis wants. The world's up is {0,1,0}, so the dot is the rotated up vector's y. Expects a
// unit quaternion - SanitizePose() normalizes every pose the XR layer hands up, so the head's is.
inline float HeadUpDotWorldUp(const Quat& headOrientation) { return headOrientation.Rotate(Vec3{0, 1, 0}).y; }
// Advances SharedPlaceReclined() by one sample and returns the state it reached. Idempotent
// within a frame - feeding it the same head twice cannot move the state - so every placement
// calls it with the head pose it was handed instead of relying on one caller per frame.
bool UpdateSharedPlaceReclined(float headUpDotWorldUp);
// The frame the placements use: the head's own when the gaze is steep OR the head is reclined.
bool PlaceUsesHeadFrame();

class WindowManager {
   public:
    bool Init(UiRenderer* ui, SceneRenderer* scene);
    Window* Create(const std::string& id, WindowKind kind, bool pinByDefault = false);
    // Apply an anchor's translation and rotation without changing any relative layout.
    void FollowAnchorMove(const Window& anchor, const Pose& before);
    Window* Find(const std::string& id);
    void Remove(const std::string& id);
    std::vector<std::unique_ptr<Window>>& All() { return m_windows; }

    // Places a window in front of the head at `distance`, offset in head-yaw space.
    static Pose PlaceInFront(const Pose& head, float distance, float yawOffsetDeg = 0, float heightOffset = 0,
                             float pitchDeg = 0);
    // `headOrientation` is used when the window is right above or below the head.
    static Quat FaceTowards(const Vec3& position, const Vec3& target, const Quat* headOrientation = nullptr);

    WindowHit Raycast(const Vec3& origin, const Vec3& dir);

    struct HandRay {
        bool valid = false;
        bool isHand = false;
        Vec3 origin, dir;
        bool triggerDown = false;
        bool triggerPressed = false;
        bool triggerReleased = false;
        bool gripDown = false;
        bool gripPressed = false;
        bool gripReleased = false;
        float scroll = 0;        // thumbstick y (for UI scrolling)
        float push = 0;          // thumbstick y while dragging (distance)
        float resize = 0;        // thumbstick x while dragging (width scale)
    };
    // Handles move/resize and routes pointers to UI windows.
    // Returns per hand the hit (for laser drawing / video pointer).
    void Update(const HandRay hands[2], const Pose& head, float dt, float time, WindowHit hits[2]);
    // Redraws dirty UI canvases.
    void RenderCanvases(float dt, float time);
    // Draws a UI window's content into another target (a compositor layer's image).
    void RenderCanvasTo(Window& w, GLuint fbo, int width, int height, float dt, float time);
    // Back to front from the head, once per frame, for both eyes and the compositor layers alike.
    // A window only moves past another when it's clearly nearer, so two at about the same
    // distance don't swap from frame to frame.
    void SortForDrawing(const Vec3& head);
    const std::vector<Window*>& DrawOrder() const { return m_order; }
    // Overlaps are settled per pixel by depth, so windows that cross look right too.
    void Draw(SceneRenderer& scene);
    bool Dragging() const { return m_drag.window != nullptr; }
    const Window* DraggedWindow() const { return m_drag.window; }
    bool IsHandCapturedByUi(int h) const;
    Ui& UiContext() { return *m_ui; }
    bool ConsumeHaptic() {
        const bool h = m_hapticPending;
        m_hapticPending = false;
        return h;
    }
    int HapticHand() const { return m_hapticHand; }

   private:
    void RenderChrome(Window& w, HitZone hover, bool dragging);
    void PurgeRemoved();

    UiRenderer* m_r = nullptr;
    SceneRenderer* m_scene = nullptr;
    std::unique_ptr<Ui> m_ui;
    std::vector<std::unique_ptr<Window>> m_windows;
    std::vector<std::string> m_orderIds;  // last frame's order
    std::vector<Window*> m_order;
    std::unordered_map<std::string, PointerState> m_pointers;
    std::unordered_map<std::string, HitZone> m_chromeHover;

    struct Drag {
        Window* window = nullptr;
        int hand = -1;
        HitZone zone = HitZone::None;
        float distance = 1;
        Vec3 offsetLocal;     // window centre relative to the grab point, in window space
        float startWidth = 1;
        float startSpan = 1;
        float angle0 = 0, roll0 = 0;  // tilting
        // The grid lines the drag is on, so crossing one can pulse the controller once (see
        // ui/window_detent_logic.h). Seeded when the drag starts, so it never pulses on the grab.
        long detentDistance = 0;
        long detentWidth = 0;
    } m_drag;
    bool m_hapticPending = false;
    int m_hapticHand = 1;
    int m_pressHand = -1;  // the hand whose press on a UI window is still held (it owns the pointer)
    std::string m_pressWindowId;  // the window that captured the press, kept while the hand holds it
    Vec2 m_pressPos{0, 0};        // last pointer position inside that window, in its canvas pixels
};

}  // namespace rv
