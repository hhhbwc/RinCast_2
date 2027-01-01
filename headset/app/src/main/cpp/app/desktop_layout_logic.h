// The per-monitor desktop arrangement, kept on the headset only.
//
// Pure logic on purpose (only nlohmann/json and the standard library): it is unit-tested on the
// host exactly as it runs on the headset, the same split app/monitor_layout_logic.h already uses.
//
// Why this exists: the only layout the headset used to remember was one global triple - a
// distance, a width and a height offset (App::SaveDesktopLayout) - so every screen a user had
// dragged into a stack, a corner or a second row went back to the default arc on the next
// connection. This keeps each streamed monitor's own window instead: which way it faces, how far
// it sits, how high, how wide, how curved and how far it was tilted.
//
// Why HEAD-RELATIVE and not a world pose (UX P1-2 / P1-3): the first version of this stored the
// window's absolute world position and quaternion. A world pose says nothing about where the
// picture is relative to the person, so the restored screen was wherever the room happened to put
// it - 40 deg off the gaze at the desk, and straight BEHIND the user after they turned around,
// while the arc branch it was mixed with put a screen 5.7 deg off the gaze. Storing the offset in
// the head's own frame makes a restore land in front of the eyes again, in the SAME coordinates
// WindowManager::PlaceInFront and ComputeMonitorArcYawDeg use, so a remembered screen and a new
// one share one frame instead of two.
//
// It is a headset-local key. It never goes into HeadsetSettings::StreamSettingsJson(), so the PC
// handshake wire is untouched (shared/include/rc/protocol.h is frozen).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <vector>

#include "nlohmann/json.hpp"

namespace rv {

// One streamed monitor's window, as the user last left it, measured from the head that was
// wearing it. Every field is in the frame WindowManager::PlaceInFront places in, so restoring is
// one call: PlaceInFront(head, distM, yawDeg, heightOffM) and then width/curve/roll on top.
struct DesktopWindowLayout {
    int streamId = 0;       // the "monitor-N" window's N (a uint8 stream id)
    float yawDeg = 0;       // horizontal angle from the head's forward, PlaceInFront's yawOffsetDeg
    float distM = 0;        // metres from the head, measured perpendicular to the up axis
    float heightOffM = 0;   // metres along the up axis (the head's own when reclined, the world's when not)
    float widthM = 0;       // content width in meters
    float curveRadius = 0;  // meters, 0 = flat
    float roll = 0;         // radians, the manual tilt handle's angle

    bool operator==(const DesktopWindowLayout&) const = default;
};

// Bounds for the clamps below. They are the same numbers the window itself enforces, so a saved
// arrangement can never come back somewhere the live window could not have been.
inline constexpr int kDesktopLayoutMaxEntries = 16;        // a desktop stream is a uint8 id; 16 is generous
inline constexpr float kDesktopLayoutYawLimitDeg = 180.f;  // a full circle; beyond it the angle wrapped wrong
inline constexpr float kDesktopLayoutDistMinM = 0.35f;     // ui/window.cpp's drag clamp, both ends
inline constexpr float kDesktopLayoutDistMaxM = 15.f;
inline constexpr float kDesktopLayoutHeightMinM = -0.8f;   // app.cpp's kDesktopHeightSaveMinM/MaxM, so the
inline constexpr float kDesktopLayoutHeightMaxM = 1.5f;    // remembered offset spans what a drag can save
inline constexpr float kDesktopLayoutWidthMinM = 0.35f;    // ui/window.h's Window::minWidthM/maxWidthM
inline constexpr float kDesktopLayoutWidthMaxM = 6.f;
inline constexpr float kDesktopLayoutCurveMaxM = 20.f;     // curveRadius = distance / curvature
inline constexpr float kDesktopLayoutRollLimit = 1.4f;     // ui/window.cpp's tilt handle limit
inline constexpr float kDesktopLayoutPi = 3.14159265358979f;
// Below this a direction has no usable length, so nothing can be measured against it.
inline constexpr float kDesktopLayoutMinLenSq = 1e-12f;

// A plain 3-vector, so this header stays free of the renderer's math types (gfx/math.h pulls in
// GL). The callers in app.cpp build one from a Vec3 field by field.
struct DesktopVec3 {
    float x = 0, y = 0, z = 0;
};

// The head frame a capture is measured in and a restore is rebuilt from. `forward` is the head's
// UNFLATTENED Forward() and `up` is its own Up(); `headFrame` is rv::PlaceUsesHeadFrame() at that
// moment, and it is what decides whether the pair is used as-is or flattened against the world -
// exactly the branch WindowManager::PlaceInFront takes (ui/window.cpp:157-176), so a capture and
// the restore that reads it back agree about which frame they are in.
struct DesktopHeadFrame {
    DesktopVec3 position;
    DesktopVec3 forward;
    DesktopVec3 up;
    bool headFrame = false;
};

// True when the entry is worth keeping at all. A stream id outside uint8, a non-finite number
// anywhere, or a distance/width outside what a monitor window may have, all mean the entry came
// from a corrupt or hand-edited settings.json - or from the world-pose schema this replaced, which
// has no "dist" member and so reads back as distM = 0. Dropping it leaves the rest of the
// arrangement intact and sends that screen to the arc, which is more useful than clamping a
// nonsense placement onto a real screen.
inline bool DesktopWindowLayoutUsable(const DesktopWindowLayout& l) {
    if (l.streamId < 0 || l.streamId > 255) return false;
    const float v[6] = {l.yawDeg, l.distM, l.heightOffM, l.widthM, l.curveRadius, l.roll};
    for (float f : v)
        if (!std::isfinite(f)) return false;
    // The two that decide whether this is a window at all. Everything else SanitizeDesktop-
    // WindowLayout can bring back inside the bounds without inventing a placement.
    if (l.distM < kDesktopLayoutDistMinM || l.distM > kDesktopLayoutDistMaxM) return false;
    if (l.widthM < kDesktopLayoutWidthMinM || l.widthM > kDesktopLayoutWidthMaxM) return false;
    return true;
}

// Brings one entry inside the bounds: wraps the yaw, limits the height offset to what a drag can
// save, flattens an impossible curve and limits the tilt to what the handle itself allows. An
// entry that is not usable comes back default-constructed, so callers can test the result instead
// of testing twice. distM and widthM are already inside their bounds - DesktopWindowLayoutUsable
// checked them and rejects rather than clamps - so they are passed through untouched.
inline DesktopWindowLayout SanitizeDesktopWindowLayout(const DesktopWindowLayout& in) {
    if (!DesktopWindowLayoutUsable(in)) return {};
    DesktopWindowLayout out = in;
    out.yawDeg = std::clamp(out.yawDeg, -kDesktopLayoutYawLimitDeg, kDesktopLayoutYawLimitDeg);
    out.heightOffM = std::clamp(out.heightOffM, kDesktopLayoutHeightMinM, kDesktopLayoutHeightMaxM);
    if (out.curveRadius < 0.f) out.curveRadius = 0.f;
    out.curveRadius = std::min(out.curveRadius, kDesktopLayoutCurveMaxM);
    out.roll = std::clamp(out.roll, -kDesktopLayoutRollLimit, kDesktopLayoutRollLimit);
    return out;
}

namespace detail {

// The two unit axes and the right vector PlaceInFront would use for this head: the head's own
// frame when `headFrame`, the world's otherwise. Shared by the capture and the rebuild below so
// the round trip cannot drift apart at one of the two ends. Returns false when an axis is
// degenerate, which makes the caller produce an unusable entry rather than a NaN.
inline bool DesktopLayoutAxes(const DesktopHeadFrame& h, DesktopVec3& fwd, DesktopVec3& up, DesktopVec3& right) {
    fwd = h.forward;
    if (!h.headFrame) fwd.y = 0.f;
    const float fwdLenSq = fwd.x * fwd.x + fwd.y * fwd.y + fwd.z * fwd.z;
    up = h.headFrame ? h.up : DesktopVec3{0.f, 1.f, 0.f};
    const float upLenSq = up.x * up.x + up.y * up.y + up.z * up.z;
    const bool ok = std::isfinite(fwdLenSq) && std::isfinite(upLenSq) && fwdLenSq > kDesktopLayoutMinLenSq &&
                    upLenSq > kDesktopLayoutMinLenSq;
    if (!ok) return false;
    const float invF = 1.f / std::sqrt(fwdLenSq), invU = 1.f / std::sqrt(upLenSq);
    fwd = {fwd.x * invF, fwd.y * invF, fwd.z * invF};
    up = {up.x * invU, up.y * invU, up.z * invU};
    // Cross(fwd, up): the sign convention WindowManager::PlaceInFront's AxisAngle(up, -yawDeg)
    // undoes exactly, and the one app.cpp's drag-end arc measurement already uses.
    right = {fwd.y * up.z - fwd.z * up.y, fwd.z * up.x - fwd.x * up.z, fwd.x * up.y - fwd.y * up.x};
    const float rLenSq = right.x * right.x + right.y * right.y + right.z * right.z;
    if (!(std::isfinite(rLenSq)) || !(rLenSq > kDesktopLayoutMinLenSq)) return false;
    const float invR = 1.f / std::sqrt(rLenSq);
    right = {right.x * invR, right.y * invR, right.z * invR};
    return true;
}

}  // namespace detail

// The inverse of WindowManager::PlaceInFront(head, distM, yawDeg, heightOffM, 0): takes a window's
// world position apart into the head-relative triple a restore puts back together. Written as a
// pure function so the round trip is unit-tested on the host (tools/headset-tests) rather than
// reasoned about. A degenerate head frame yields a default-constructed, therefore unusable, entry.
//
// distM is the component PERPENDICULAR to the up axis, not the straight-line head-to-window
// distance: PlaceInFront adds `dir * distM` and `up * heightOffM` as two orthogonal legs, so the
// straight-line length is hypot(distM, heightOffM). Storing that instead would push every
// restored screen further away by its own height offset, and the round trip would not close.
inline DesktopWindowLayout CaptureDesktopLayoutFromPoses(int streamId, const DesktopHeadFrame& head,
                                                         const DesktopVec3& windowPos, float widthM,
                                                         float curveRadius, float roll) {
    DesktopWindowLayout out;
    out.streamId = streamId;
    out.widthM = widthM;
    out.curveRadius = curveRadius;
    out.roll = roll;
    DesktopVec3 fwd, up, right;
    if (!detail::DesktopLayoutAxes(head, fwd, up, right)) return out;
    const float dx = windowPos.x - head.position.x;
    const float dy = windowPos.y - head.position.y;
    const float dz = windowPos.z - head.position.z;
    if (!std::isfinite(dx) || !std::isfinite(dy) || !std::isfinite(dz)) return out;  // distM still 0 -> unusable
    out.heightOffM = dx * up.x + dy * up.y + dz * up.z;
    const float hx = dx - up.x * out.heightOffM;
    const float hy = dy - up.y * out.heightOffM;
    const float hz = dz - up.z * out.heightOffM;
    const float horizLen = std::sqrt(hx * hx + hy * hy + hz * hz);
    // A window sitting on the up axis has no horizontal direction to take a yaw from; the entry
    // is unusable (distM 0 is below the drag clamp) and that screen falls back to the arc.
    if (!(horizLen > 1e-6f) || !std::isfinite(horizLen)) return out;  // distM still 0 -> unusable
    out.distM = horizLen;
    const float alongFwd = hx * fwd.x + hy * fwd.y + hz * fwd.z;
    const float alongRight = hx * right.x + hy * right.y + hz * right.z;
    out.yawDeg = std::atan2(alongRight, alongFwd) * 180.f / kDesktopLayoutPi;
    return out;
}

// Rebuilds the world position a captured entry describes, for the given head. Mirrors the
// position half of WindowManager::PlaceInFront with pitchDeg = 0 (ui/window.cpp:174):
//   pos = head.position + (fwd * cos(yaw) + right * sin(yaw)) * distM + up * heightOffM
// which is exactly AxisAngle(up, -yawDeg).Rotate(fwd) * distM by Rodrigues, since fwd is
// perpendicular to up. The app restores through the real PlaceInFront; this copy exists so the
// round trip above is testable on the host, and it must be kept in step with that function.
// A degenerate head frame returns the head position itself rather than a NaN.
inline DesktopVec3 RebuildDesktopLayoutPosition(const DesktopHeadFrame& head, const DesktopWindowLayout& l) {
    DesktopVec3 fwd, up, right;
    if (!detail::DesktopLayoutAxes(head, fwd, up, right)) return head.position;
    const float yawRad = l.yawDeg * kDesktopLayoutPi / 180.f;
    const float c = std::cos(yawRad), s = std::sin(yawRad);
    const float dirX = fwd.x * c + right.x * s;
    const float dirY = fwd.y * c + right.y * s;
    const float dirZ = fwd.z * c + right.z * s;
    return {head.position.x + dirX * l.distM + up.x * l.heightOffM,
            head.position.y + dirY * l.distM + up.y * l.heightOffM,
            head.position.z + dirZ * l.distM + up.z * l.heightOffM};
}

// The stored shape: a JSON array of one object per monitor, in the order given. Compact keys,
// because settings.json is written on every layout change and read back whole. The keys are the
// new head-relative ones; an entry written by the world-pose schema this replaced has no "dist"
// member, reads back as distM = 0, and is dropped by DesktopWindowLayoutUsable - which is the
// whole migration story, the feature having never shipped with the old keys.
inline nlohmann::json DesktopLayoutsToJson(const std::vector<DesktopWindowLayout>& layouts) {
    nlohmann::json out = nlohmann::json::array();
    for (const DesktopWindowLayout& l : layouts) {
        nlohmann::json e;
        e["id"] = l.streamId;
        e["yaw"] = l.yawDeg;
        e["dist"] = l.distM;
        e["hOff"] = l.heightOffM;
        e["width"] = l.widthM;
        e["curve"] = l.curveRadius;
        e["roll"] = l.roll;
        out.push_back(std::move(e));
    }
    return out;
}

// Reads the stored shape back, sanitizing every entry and dropping the ones that cannot be used,
// the duplicates and anything past kDesktopLayoutMaxEntries. Order is preserved exactly and the
// FIRST entry for a stream id wins, so ToJson(FromJson(ToJson(v))) == ToJson(v) for any v that was
// itself produced by SanitizeDesktopWindowLayout - the round trip the settings file depends on.
inline std::vector<DesktopWindowLayout> DesktopLayoutsFromJson(const nlohmann::json& j) {
    std::vector<DesktopWindowLayout> out;
    if (!j.is_array()) return out;
    for (const auto& e : j) {
        if (int(out.size()) >= kDesktopLayoutMaxEntries) break;
        if (!e.is_object()) continue;
        const auto id = e.find("id");
        if (id == e.end() || !id->is_number_integer()) continue;
        auto field = [&e](const char* key, float fallback) {
            const auto it = e.find(key);
            return (it != e.end() && it->is_number()) ? it->get<float>() : fallback;
        };
        DesktopWindowLayout l;
        l.streamId = id->get<int>();
        l.yawDeg = field("yaw", 0.f);
        l.distM = field("dist", 0.f);
        l.heightOffM = field("hOff", 0.f);
        l.widthM = field("width", 0.f);
        l.curveRadius = field("curve", 0.f);
        l.roll = field("roll", 0.f);
        bool duplicate = false;
        for (const DesktopWindowLayout& kept : out)
            if (kept.streamId == l.streamId) duplicate = true;
        if (duplicate || !DesktopWindowLayoutUsable(l)) continue;
        out.push_back(SanitizeDesktopWindowLayout(l));
    }
    return out;
}

// What App::LayoutMonitors writes to a screen that has no remembered entry - its arc slot. The
// r33 P2: the else branch used to leave `roll` untouched, so "reset layout" (which clears
// desktopLayouts, deleting the entry that carried a dragged tilt back in) could not level a
// screen the user had tilted, and the next drag/capture saved the stale roll back. An arc slot is
// always level, and its curve follows the global curvature, exactly as before - only the roll
// handling changed.
struct DesktopWindowPoseState {
    float widthM;
    float curveRadius;
    float roll;
};

inline DesktopWindowPoseState ApplyDesktopArcSlot(const DesktopWindowPoseState& current, float arcWidthM,
                                                  float curvature, float distanceM) {
    DesktopWindowPoseState out = current;
    out.widthM = arcWidthM;
    out.curveRadius = curvature > 0.02f ? distanceM / std::max(0.05f, curvature) : 0.f;
    out.roll = 0.f;
    return out;
}

}  // namespace rv
