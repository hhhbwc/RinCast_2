#include "../app/src/main/cpp/ui/window.h"
#include "../app/src/main/cpp/app/settings.h"
#include "rc/platform.h"
#include <cstdio>
#include <cstdlib>

using namespace rv;
// Purging a removed window is exercised without creating graphics resources.
namespace rv { void RenderTarget::Destroy() {} }
namespace rc { void Log(LogLevel, const char*, ...) {} }
static void Check(bool condition, const char* message) {
    if (!condition) { std::fprintf(stderr, "FAIL: %s\n", message); std::exit(1); }
}
static bool Near(Vec3 a, Vec3 b) { return Length(a - b) < 0.0001f; }
static void CheckPose(const Pose& a, const Pose& b, const char* message) {
    Check(Near(a.position, b.position) && Near(a.Forward(), b.Forward()) && Near(a.Up(), b.Up()), message);
}

int main() {
    HeadsetSettings settings, restored;
    Check(!settings.pinWindowsByDefault, "existing settings default to free windows");
    settings.pinWindowsByDefault = true;
    restored.FromJson(settings.ToJson());
    Check(restored.pinWindowsByDefault, "default pin setting survives serialization");
    WindowManager wm;
    Window* dock = wm.Create("dock", WindowKind::Ui);
    dock->movementAnchor = true;
    Window* pinned = wm.Create("monitor-1", WindowKind::Video, true);
    Window* free = wm.Create("monitor-2", WindowKind::Video);
    Window* hidden = wm.Create("monitor-3", WindowKind::Video, true);
    pinned->pose.position = {0.2f, 1, -2};
    hidden->pose.position = {-1, 0.5f, -1.5f};
    free->pose.position = {1, 1, -2};
    const Pose freeBefore = free->pose, hiddenBefore = hidden->pose;
    Check(pinned->pinnable && pinned->pinned && !free->pinned, "new windows honor default");
    Check(wm.Create("monitor-1", WindowKind::Video, false)->pinned, "stream reconfiguration preserves manual pin");
    Pose before = dock->pose;
    const Pose relative = before.Inverse() * pinned->pose;
    dock->pose = {Quat::Yaw(0.8f), {0.5f, 0.3f, -0.2f}};
    wm.FollowAnchorMove(*dock, before);
    CheckPose(dock->pose.Inverse() * pinned->pose, relative, "translation and rotation preserve relative layout");
    CheckPose(free->pose, freeBefore, "unpinned screen stays in world space");
    Check(!Near(hidden->pose.position, hiddenBefore.position), "hidden pinned screen follows too");
    // Moving a pinned screen individually establishes a new offset without snapping.
    pinned->pose.position = {0.7f, 1.2f, -1};
    const Pose movedRelative = dock->pose.Inverse() * pinned->pose;
    before = dock->pose;
    dock->pose.position.x += 0.2f;
    wm.FollowAnchorMove(*dock, before);
    CheckPose(dock->pose.Inverse() * pinned->pose, movedRelative, "individual placement remains adjustable");
    pinned->pinned = false;
    const Pose unpinned = pinned->pose;
    before = dock->pose; dock->pose.position.y += 0.3f;
    wm.FollowAnchorMove(*dock, before);
    CheckPose(pinned->pose, unpinned, "unpinning detaches without moving");

    // Dragging the actual dock handle must invoke group movement, not just the helper.
    dock->visible = true; dock->appear = 1;
    WindowManager::HandRay drag[2]; WindowHit dragHits[2];
    drag[0].valid = drag[0].triggerDown = drag[0].triggerPressed = true;
    drag[0].origin = dock->ChromePose().Transform({0, 0, 1});
    drag[0].dir = dock->pose.Forward();
    const Pose dragRelative = dock->pose.Inverse() * hidden->pose;
    wm.Update(drag, {}, 0.016f, 1, dragHits);
    Check(wm.Dragging(), "dock handle starts dragging");
    drag[0].triggerPressed = false; drag[0].origin.x += 0.2f;
    wm.Update(drag, {}, 0.016f, 2, dragHits);
    CheckPose(dock->pose.Inverse() * hidden->pose, dragRelative, "dragging dock carries pinned windows");

    // Exercise the actual chrome hit testing and press handling, including debounce.
    WindowManager clicks;
    Window* w = clicks.Create("screen", WindowKind::Video);
    w->visible = true; w->appear = 1; w->pose.position = {0, 0, -1};
    WindowManager::HandRay hands[2]; WindowHit hits[2];
    hands[0].valid = hands[0].triggerDown = hands[0].triggerPressed = true;
    hands[0].origin = w->ChromePose().Transform({0.3f * w->widthM, 0, 1});
    hands[0].dir = {0, 0, -1};
    clicks.Update(hands, {}, 0.016f, 1, hits);
    Check(hits[0].zone == HitZone::Pin && w->pinned && !clicks.Dragging(), "pin toggles without dragging or clicking content");
    hands[0].triggerPressed = false;
    clicks.Update(hands, {}, 0.016f, 2, hits);
    Check(w->pinned, "held trigger does not toggle again");
    hands[0].triggerPressed = true;
    clicks.Update(hands, {}, 0.016f, 3, hits);
    Check(!w->pinned, "next press unpins");
    clicks.Remove("screen");
    clicks.Update(hands, {}, 0.016f, 4, hits);
    Check(!clicks.Find("screen"), "removed windows are purged safely");
    std::puts("Window pinning tests passed");
}
