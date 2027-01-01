// Pure decision logic for where a summoned keyboard appears (UX R1-B: gaze first, the
// remembered pose as the fallback). No Android, GL, OpenXR or json dependency, so this
// header compiles and tests on the host (tools/headset-tests, .patchwork/ux_fix).
// app.cpp keeps the pose math and the settings access; only the decision lives here.
//
// The problem: PlaceOrRestoreKeyboard used to restore the remembered pose unconditionally,
// so lying on your side watching a video and pressing X put the keyboard wherever it had
// been dragged to - possibly metres away and out of view. The only escape was to reach
// that far keyboard's own recenter key or to dig through the settings page.
//
// Rule (UX P2-5). The offset from the head to the remembered pose is split over the HEAD'S
// OWN three axes and each pair is tested separately, because reachability is not the same in
// every direction:
//   horizontal angle (forward/right plane) > 45 deg -> place fresh in front of the eyes
//   vertical   angle (forward/up    plane) > 25 deg -> place fresh in front of the eyes
//   |remembered keyboard - head|           > 2.5 m  -> place fresh in front of the eyes
//   otherwise                                       -> restore the remembered pose
//
// Why anisotropic: the single 45 deg cone this replaces was rotationally symmetric around the
// gaze, so a keyboard 0.4 m BELOW the eyes at 0.8 m forward - 26.6 deg, under the desk edge
// and out of reach of the hands - was restored, while one 26.6 deg to the SIDE, perfectly
// reachable, was relocated. Down is the direction neither the hands nor the lap cover, so it
// gets the tighter limit; sideways keeps the wide one.
//
// The 25 deg vertical limit is a CONSERVATIVE PAPER VALUE, not a measurement. It has to be
// calibrated on a real headset (PICO 4, side-lying, the posture the whole rule exists for)
// before it can be called tuned. The 45 deg horizontal limit is the one R1-B shipped with and
// is unchanged, as is the 2.5 m distance.
//
// Boundary: exactly 45 deg horizontal, exactly 25 deg vertical and exactly 2.5 m all resolve
// to "restore" (no relocation), and the epsilons below pin that side against float rounding,
// so a keyboard the user parked at the edge of the rule stays put instead of flickering
// between the two behaviors.
//
// Placing fresh never clears the remembered pose: the user keeps their layout, and sitting
// back in the old posture summons the keyboard there again. Dragging the fresh placement
// overwrites the memory through the existing "save on drag end / save on hide" path.
#pragma once

#include <cmath>

namespace rv {

// cos(45 deg): the HORIZONTAL limit. Stored as a cosine so the decision needs no
// trigonometry at runtime.
inline constexpr float kSummonViewAngleCosThreshold = 0.70710678f;
// The same threshold in degrees. Documentation and tests only; never used to decide.
inline constexpr float kSummonViewAngleDeg = 45.f;
// cos(25 deg): the VERTICAL limit. See the anisotropy note above - and the note that 25 deg
// is a paper value awaiting a real-headset calibration.
inline constexpr float kSummonViewElevCosThreshold = 0.90630779f;
inline constexpr float kSummonViewElevDeg = 25.f;
// Straight-line distance from the head beyond which the remembered pose is abandoned.
inline constexpr float kSummonViewMaxDistM = 2.5f;

// Boundary tolerances, both resolving to the "restore the remembered pose" side.
inline constexpr float kSummonCosEpsilon = 1e-5f;
inline constexpr float kSummonDistEpsilonM = 1e-4f;
// A vector whose squared length is not above this is degenerate (no usable direction).
inline constexpr float kSummonMinLenSq = 1e-12f;

// The head frame the decision measures in. A struct rather than twelve positional floats:
// the split is over three axes now, and swapping `right` and `up` at a call site would be
// invisible in the source while silently exchanging the 45 deg and the 25 deg limit. The
// three axes are expected orthonormal (Pose::Forward/Right/Up are) and each is normalized
// here anyway, so any non-degenerate length is accepted for each of them.
struct KeyboardSummonFrame {
    float headX = 0, headY = 0, headZ = 0;     // head position, world metres
    float viewX = 0, viewY = 0, viewZ = -1;    // gaze direction
    float rightX = 1, rightY = 0, rightZ = 0;  // the head's own right
    float upX = 0, upY = 1, upZ = 0;           // the head's own up
};

// Why the summon decision came out the way it did. Ordered cheapest-first: a bad input
// beats everything, then distance, then the two angle tests, so a pose that is both far and
// behind the user reports kTooFar.
enum class KeyboardSummonReason {
    kInView = 0,    // inside both angles and close enough: restore the remembered pose
    kBadInput = 1,  // non-finite or degenerate input: nothing sane to restore
    kTooFar = 2,    // further than kSummonViewMaxDistM from the head
    kOffView = 3,   // outside the 45 deg horizontal OR the 25 deg vertical limit
};

inline const char* KeyboardSummonReasonName(KeyboardSummonReason reason) {
    switch (reason) {
        case KeyboardSummonReason::kInView: return "in-view";
        case KeyboardSummonReason::kBadInput: return "bad-input";
        case KeyboardSummonReason::kTooFar: return "too-far";
        case KeyboardSummonReason::kOffView: return "off-view";
    }
    return "unknown";
}

// Decides where a summoned keyboard belongs.
//   f:     the head frame - position, gaze, and the head's own right and up.
//   kb*:   the remembered keyboard position, world space (metres).
inline KeyboardSummonReason ClassifyKeyboardSummon(const KeyboardSummonFrame& f, float kbX, float kbY, float kbZ) {
    const bool finite = std::isfinite(f.headX) && std::isfinite(f.headY) && std::isfinite(f.headZ) &&
                        std::isfinite(f.viewX) && std::isfinite(f.viewY) && std::isfinite(f.viewZ) &&
                        std::isfinite(f.rightX) && std::isfinite(f.rightY) && std::isfinite(f.rightZ) &&
                        std::isfinite(f.upX) && std::isfinite(f.upY) && std::isfinite(f.upZ) &&
                        std::isfinite(kbX) && std::isfinite(kbY) && std::isfinite(kbZ);
    if (!finite) return KeyboardSummonReason::kBadInput;
    const float viewLenSq = f.viewX * f.viewX + f.viewY * f.viewY + f.viewZ * f.viewZ;
    const float rightLenSq = f.rightX * f.rightX + f.rightY * f.rightY + f.rightZ * f.rightZ;
    const float upLenSq = f.upX * f.upX + f.upY * f.upY + f.upZ * f.upZ;
    // No usable gaze, or no usable axis to split the offset over: the remembered pose cannot
    // be shown to be in view, so place fresh rather than guess.
    if (!(viewLenSq > kSummonMinLenSq)) return KeyboardSummonReason::kBadInput;
    if (!(rightLenSq > kSummonMinLenSq)) return KeyboardSummonReason::kBadInput;
    if (!(upLenSq > kSummonMinLenSq)) return KeyboardSummonReason::kBadInput;
    const float dx = kbX - f.headX, dy = kbY - f.headY, dz = kbZ - f.headZ;
    const float distSq = dx * dx + dy * dy + dz * dz;
    // A remembered pose sitting on the head itself is corrupt data, not a placement.
    if (!(distSq > kSummonMinLenSq)) return KeyboardSummonReason::kBadInput;
    const float dist = std::sqrt(distSq);
    if (dist > kSummonViewMaxDistM + kSummonDistEpsilonM) return KeyboardSummonReason::kTooFar;
    // The offset's component along each normalized head axis.
    const float fwdComp = (f.viewX * dx + f.viewY * dy + f.viewZ * dz) / std::sqrt(viewLenSq);
    const float rightComp = (f.rightX * dx + f.rightY * dy + f.rightZ * dz) / std::sqrt(rightLenSq);
    const float upComp = (f.upX * dx + f.upY * dy + f.upZ * dz) / std::sqrt(upLenSq);
    // Horizontal: the angle the (forward, right) projection of the offset spans, measured from
    // the gaze. A pose behind the head gives fwdComp < 0, so the cosine goes negative and the
    // test relocates it - exactly what the isotropic cone did for that case.
    const float cosHoriz = fwdComp / std::sqrt(fwdComp * fwdComp + rightComp * rightComp);
    // !(a >= b) also catches a NaN cosine, which must never be read as "in view". Here the NaN
    // case is a pose straight up or straight down (both components zero), and relocating it is
    // the right answer, so the same form covers both.
    if (!(cosHoriz >= kSummonViewAngleCosThreshold - kSummonCosEpsilon)) return KeyboardSummonReason::kOffView;
    // Vertical: the same measure in the (forward, up) plane, against the tighter limit.
    const float cosVert = fwdComp / std::sqrt(fwdComp * fwdComp + upComp * upComp);
    if (!(cosVert >= kSummonViewElevCosThreshold - kSummonCosEpsilon)) return KeyboardSummonReason::kOffView;
    return KeyboardSummonReason::kInView;
}

// True when the remembered pose must be ignored and the keyboard placed in front of the eyes.
inline bool ShouldSummonKeyboardInFrontOfView(const KeyboardSummonFrame& f, float kbX, float kbY, float kbZ) {
    return ClassifyKeyboardSummon(f, kbX, kbY, kbZ) != KeyboardSummonReason::kInView;
}

}  // namespace rv
