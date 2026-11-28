#!/usr/bin/env python3
"""Drift guard: pc/streamer/ui/index.html slider attributes must match rc::bounds.

Regular sliders: min/max equal the bounds.
pct-auto sliders: min == data-auto-floor == k*Min - step (the leftmost cell IS the
Auto slot, see app.js rangeText/submit) and max == k*Max. The convention is
documented in shared/include/rc/settings_bounds.h.
"""
import argparse
import json
import re
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent

# setting -> (min constant, max constant, unit, slider step)
CONTRACT = {
    "foveaSize": ("kFoveaSizeMin", "kFoveaSizeMax", "pct-auto", 0.05),
    "foveaPeriphery": ("kFoveaPeripheryMin", "kFoveaPeripheryMax", "pct-auto", 0.05),
    "vrBitrateMbps": ("kVrBitrateMin", "kVrBitrateMax", None, None),
    "desktopBitrateMbps": ("kDesktopBitrateMin", "kDesktopBitrateMax", None, None),
}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--json", "--out", dest="out", type=Path, required=True)
    args = parser.parse_args()

    header = (REPO / "shared/include/rc/settings_bounds.h").read_text(encoding="utf-8")
    bounds = {
        name: float(value)
        for name, value in re.findall(r"inline constexpr (?:float|int)\s+(k\w+)\s*=\s*([0-9.]+)f?;", header)
    }
    expected = {key for contract in CONTRACT.values() for key in contract[:2]}
    missing = expected - set(bounds)
    assert not missing, f"settings_bounds.h is missing constants: {sorted(missing)}"

    html = (REPO / "pc/streamer/ui/index.html").read_text(encoding="utf-8")
    sliders = {}
    for m in re.finditer(r'<input type="range"[^>]*>', html):
        tag = m[0]
        setting = re.search(r'data-setting="(\w+)"', tag)
        if not setting:
            continue
        sliders[setting[1]] = dict(re.findall(r'(data-unit|data-auto-floor|min|max|step)="([^"]*)"', tag))

    problems = []
    for setting, (lo_key, hi_key, unit, step) in CONTRACT.items():
        if setting not in sliders:
            problems.append(f"{setting}: slider missing from index.html")
            continue
        attrs = sliders[setting]
        lo, hi = bounds[lo_key], bounds[hi_key]
        if unit and attrs.get("data-unit") != unit:
            problems.append(f"{setting}: data-unit {attrs.get('data-unit')!r} != {unit!r}")
        got_min = float(attrs.get("min", "nan"))
        got_max = float(attrs.get("max", "nan"))
        if abs(got_max - hi) > 1e-6:
            problems.append(f"{setting}: max {got_max} != {hi}")
        if unit == "pct-auto":
            floor = attrs.get("data-auto-floor")
            want_floor = lo - step
            if floor is None or abs(float(floor) - want_floor) > 1e-6:
                problems.append(f"{setting}: data-auto-floor {floor} must be {lo_key} - {step} = {want_floor} (leftmost cell is the Auto slot)")
            if floor is not None and abs(float(floor) - got_min) > 1e-6:
                problems.append(f"{setting}: min {got_min} must equal data-auto-floor {floor}")
            if abs(float(attrs.get("step", "nan")) - step) > 1e-6:
                problems.append(f"{setting}: step {attrs.get('step')} != {step}")
        else:
            if abs(got_min - lo) > 1e-6:
                problems.append(f"{setting}: min {got_min} != {lo}")

    screens = (REPO / "headset/app/src/main/cpp/app/screens.cpp").read_text(encoding="utf-8")
    if 'BarRow(ui, c, "bitrate", Tr("vr.bitrateLabel"), bitrate, float(rc::bounds::kVrBitrateMin),' not in screens or \
       'float(rc::bounds::kVrBitrateMax)' not in screens:
        problems.append("screens.cpp: VR bitrate BarRow must bind directly to rc::bounds::kVrBitrateMin/Max")

    app_js = (REPO / "pc/streamer/ui/app.js").read_text(encoding="utf-8")
    if "headsetBitrateMbps - 20" in app_js:
        problems.append("app.js: headsetBitrateMbps --fill hardcodes min=20 instead of reading input.min/max")

    result = {"status": "PASS" if not problems else "FAIL", "problems": problems,
              "checked": sorted(CONTRACT)}
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(result, indent=2), encoding="utf-8")
    if problems:
        for p in problems:
            print("BOUNDS-DRIFT:", p)
        raise SystemExit(1)
    print("bounds <-> index.html sliders in sync")


if __name__ == "__main__":
    main()
