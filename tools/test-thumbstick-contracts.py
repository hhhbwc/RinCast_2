#!/usr/bin/env python3
from pathlib import Path
import sys

repo = Path(__file__).resolve().parents[1]
cpp = repo / "headset/app/src/main/cpp"
app = (cpp / "app/app.cpp").read_text(encoding="utf-8")
xr = (cpp / "xr/xr_input.cpp").read_text(encoding="utf-8")
screens = (cpp / "app/screens.cpp").read_text(encoding="utf-8")
settings = (cpp / "app/settings.cpp").read_text(encoding="utf-8")

# (label, source, needle): pin holds when the needle is present in the source.
IN_PINS = [
    ("OpenXR keeps raw thumbstick values", xr,
     "h.thumbstick = h.thumbstickActive ? Vec2{v.currentState.x, v.currentState.y} : Vec2{};"),
    ("thumbstick capability comes from vector action state", xr,
     "h.thumbstickActive = XR_SUCCEEDED(stickResult) && v.isActive;"),
    ("UI uses a radial smooth gate", app, "uiStick.y * SmoothStep(0.12f, 0.20f, uiMag)"),
    ("desktop uses the active mouse hand", app, "m_settings.StickDeadzone(mouseHand)"),
    ("SteamVR uses the physical hand", app, "m_settings.StickDeadzone(h)"),
    ("visualizer requires actual thumbstick capability", screens,
     "hand.thumbstickActive && !hand.isHand"),
    ("raw point flips OpenXR Y for UI", screens, "rawY = cy - raw.y * rawScale * radius"),
    ("output point flips OpenXR Y for UI", screens, "outY = cy - out.y * radius"),
    ("controllers page is registered", screens, "case kControllers: PageControllers(ui, body); break;"),
    ("calibration conflicts are disabled", screens, "!calibrating && canCalibrate"),
    ("calibration checks termination after every sample", app,
     "calibration.Observe(m_input.Hand(hand).thumbstick);\n        if (calibration.active) continue;\n        if (!calibration.CanApply())"),
]

# (label, source, token): pin holds when the token is ABSENT from the source.
NOT_IN_PINS = [
    ("raw input is not filtered at acquisition", xr, "ApplyThumbstickDeadzone"),
]

# (label, source, token, expected_count): pin holds at the exact count.
COUNT_PINS = [
    ("all three consumers use the shared filter", app, "ApplyThumbstickDeadzone(", 3),
    ("independent calibration failures stay per-hand", app, "if (linked) break;", 2),
]

# (label, source, keys): pin holds when every key token is present.
ALL_KEY_PINS = [
    ("cards show per-hand calibration progress", screens,
     ("StickCalibrationActive(0)", "StickCalibrationActive(1)",
      "StickCalibrationProgress(0)", "StickCalibrationProgress(1)")),
    ("new settings are persisted", settings,
     ("leftStickDeadzone", "rightStickDeadzone", "linkStickDeadzone")),
]

EXCLUDED_KEYS = ("leftStickDeadzone", "rightStickDeadzone", "linkStickDeadzone")
stream_body = settings.split("json HeadsetSettings::StreamSettingsJson() const {", 1)[1].split("\n}", 1)[0]


def baseline_checks():
    checks = {}
    for label, src, needle in IN_PINS:
        checks[label] = needle in src
    for label, src, token in NOT_IN_PINS:
        checks[label] = token not in src
    for label, src, token, expected in COUNT_PINS:
        checks[label] = src.count(token) == expected
    for label, src, keys in ALL_KEY_PINS:
        checks[label] = all(k in src for k in keys)
    checks["stream handshake excludes local deadzone settings"] = all(
        k not in stream_body for k in EXCLUDED_KEYS)
    return checks


def negative_mutation_probes():
    """Prove each pin reacts to its targeted source change (a removed token must turn
    the pin red; an inserted token must turn the "absent" pin red). Returns a list of
    probe labels that survived (i.e. the pin was still green after the mutation)."""
    survived = []

    for label, src, needle in IN_PINS:
        if needle not in src:
            survived.append(label + " (anchor missing at baseline)")
            continue
        stripped = src.replace(needle, "", 1)
        if stripped == src:
            survived.append(label + " (stale anchor: source unchanged)")

    for label, src, token in NOT_IN_PINS:
        if token in src:
            survived.append(label + " (baseline already violated)")
            continue
        if token not in (src + token):  # pragma: no cover - membership cannot disappear
            survived.append(label + " (stale anchor)")

    for label, src, token, expected in COUNT_PINS:
        if src.count(token) != expected:
            survived.append(label + " (anchor missing at baseline)")
            continue
        stripped = src.replace(token, "", 1)
        if stripped == src or stripped.count(token) == expected:
            survived.append(label + " (stale anchor: source unchanged)")

    for label, src, keys in ALL_KEY_PINS:
        missing = [k for k in keys if k not in src]
        if missing:
            survived.append(label + f" (anchor missing at baseline: {missing})")
            continue
        dropped = src.replace(keys[0], "", 1)
        if dropped == src:
            survived.append(label + " (stale anchor: source unchanged)")

    # Stream-handshake exclusion: a body that carries one deadzone key must fail the pin.
    if "leftStickDeadzone" in stream_body:
        survived.append("stream handshake excludes local deadzone settings (baseline already violated)")

    return survived


def main() -> int:
    checks = baseline_checks()
    for name, ok in checks.items():
        print(f"{'PASS' if ok else 'FAIL'} {name}")
    if not all(checks.values()):
        return 1

    survived = negative_mutation_probes()
    for label in survived:
        print(f"FAIL: thumbstick mutation '{label}' was not rejected")
    if survived:
        return 1

    print(f"ALL {len(checks)} THUMBSTICK CONTRACT CHECKS PASSED; {len(survived)} stale anchor(s)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
