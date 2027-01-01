// Detent ("notch") detection for dragging a window: pure logic, no GL or Android, so it is
// unit-tested on the host exactly as it runs on the headset (the same split ui/window_hit_logic.h
// and ui/window_redraw_logic.h already use).
//
// Pushing a window away or resizing it is a continuous drag, which gives the hands nothing to
// feel: there is no way to tell 1.4 m from 1.5 m without reading a number. Crossing a grid line
// pulses the controller once, so the drag has steps in it while still landing between them.
#pragma once

#include <cmath>

namespace rv {

// The grids a drag pulses on. window.cpp moves the distance at up to 1.6 m/s at full stick and
// the width exponentially, so these give a few pulses a second at full deflection rather than one
// per frame. Distance is the finer of the two: 0.25 m is about the smallest step worth feeling
// when a screen is being pushed to a comfortable distance, while widths run 0.4 - 6 m and a
// 0.5 m grid keeps the pulses countable (1.0 / 1.5 / 2.0 / 2.5 m and so on).
inline constexpr float kDetentDistanceStepM = 0.25f;
inline constexpr float kDetentWidthStepM = 0.5f;

// The grid line `value` sits on: floor(value / step), counted from zero, so 1.00 m is line 4 of
// the 0.25 m grid. Returns 0 for anything unusable (a non-positive or non-finite step, a
// non-finite value) - callers seed a drag with this and then only ever ask DetentCrossed.
inline long DetentIndex(float value, float step) {
    if (!(step > 0.f) || !std::isfinite(value) || !std::isfinite(step)) return 0;
    const float q = value / step;
    // Guard the cast: a finite but huge ratio has no representable line, and reading one would be
    // undefined. The bound uses a float-exactly-representable magnitude (2147483520.f sits well
    // inside the 32-bit long range); 2147483647.f would round to 2^31 and overshoot the type.
    if (!(q > -2147483520.f) || !(q < 2147483520.f)) return 0;
    return static_cast<long>(std::floor(q));
}

// True when the value has moved onto a different grid line since `index` was last written, and
// advances `index` either way it can. One call per frame both answers and carries the state, so a
// jump over several lines pulses once, and a drag that sits still pulses never.
//
// One-line transitions carry a small hysteresis band (in detent-line units) so a value hovering
// right on a grid line does not flip the state back and forth and pulse on every frame; a jump
// over several lines still pulses immediately. The band stays under 0.04 line to keep the pinned
// upward crossing at 0.51/0.25 m (q = 2.04) firing.
inline constexpr float kDetentHysteresis = 0.02f;

inline bool DetentCrossed(float value, float step, long& index) {
    if (!(step > 0.f) || !std::isfinite(value) || !std::isfinite(step)) return false;
    const float q = value / step;
    if (!(q > -2147483520.f) || !(q < 2147483520.f)) return false;
    const long next = static_cast<long>(std::floor(q));
    if (next == index) return false;
    // Adjacency without subtraction: `next - index` on a 32-bit long is theoretically overflowing
    // UB once the two indices sit at opposite ends of the range. Equality against +1 is total.
    const bool adjacent = next == index + 1 || index == next + 1;
    if (adjacent) {
        if (next > index) {
            if (q < static_cast<float>(next) + kDetentHysteresis) return false;
        } else {
            if (q >= static_cast<float>(next + 1) - kDetentHysteresis) return false;
        }
    }
    index = next;
    return true;
}

}  // namespace rv
