#!/usr/bin/env python3
"""Offline APK integrity gate: check a built RinCast APK without a device.

Verifies, purely from the ZIP:
  - lib/arm64-v8a/librincast.so is present (the native lib actually linked in)
  - assets/ carries the licenses directory
  - the binary AndroidManifest declares INTERNET + the OpenXR action intent and
    carries the expected versionName / package name (UTF-16LE string-pool scan)
Read-only: the APK is only opened, never modified.
"""
import argparse
import json
import re
import sys
import zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent


def utf16le_needles(values):
    return {v: v.encode("utf-16-le") for v in values}


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--apk", type=Path,
                        default=REPO / "headset/app/build/outputs/apk/standard/debug/app-standard-debug.apk")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()

    problems = []
    if not args.apk.exists():
        # Tool CLI convention: exit 2 = SKIP/BLOCKED (run-offline-gates honors it).
        print(f"APK-SKIP: {args.apk} does not exist (build it first: assembleStandardDebug)")
        args.out.parent.mkdir(parents=True, exist_ok=True)
        args.out.write_text(json.dumps({"status": "SKIP", "apk": str(args.apk)}, indent=2), encoding="utf-8")
        return 2

    version = (REPO / "VERSION").read_text(encoding="utf-8").strip()
    with zipfile.ZipFile(args.apk) as apk:
        names = set(apk.namelist())
        if "lib/arm64-v8a/librincast.so" not in names:
            problems.append("lib/arm64-v8a/librincast.so missing")
        if not any(n.startswith("assets/licenses/") for n in names):
            problems.append("assets/licenses/ missing")

        manifest = apk.read("AndroidManifest.xml")
        needles = utf16le_needles(["android.permission.INTERNET",
                                   "android.permission.RECORD_AUDIO",
                                   "android.intent.action.MAIN",
                                   "android.intent.category.LAUNCHER",
                                   "com.oculus.intent.category.VR",   # Meta/Quest; PICO accepts this one too
                                   "com.htc.intent.category.VRAPP",   # HTC/Vive
                                   "org.khronos.openxr.intent.category.IMMERSIVE_HMD",
                                   "app.rincast.vr",
                                   version])
        for text, needle in needles.items():
            if needle not in manifest:
                problems.append(f"AndroidManifest: {text!r} not found")

    result = {"status": "FAIL" if problems else "PASS", "apk": str(args.apk),
              "version": version, "problems": problems}
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(result, indent=2), encoding="utf-8")
    if problems:
        for p in problems:
            print("APK-PROBLEM:", p)
        return 1
    print(f"APK integrity ok ({args.apk.name}, version {version})")
    return 0


if __name__ == "__main__":
    sys.exit(main())
