#!/usr/bin/env python3
"""Read-only PC environment preflight for RinCast: no headset, no side effects.

Checks GPU/encoder family, firewall rules and network profile, streaming port
occupancy, virtual audio devices, SteamVR paths + RinCast driver registration,
WebView2 runtime and the local settings.json. Prints [PASS]/[WARN]/[FAIL] per
item with a fix hint; `--json` writes the machine-readable report.
"""
import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent


def ps(script):
    return subprocess.run(["powershell", "-NoProfile", "-NonInteractive", "-Command", script],
                          capture_output=True, text=True, errors="replace", timeout=120)


def sh(cmd):
    if isinstance(cmd, str):
        raise TypeError("sh() requires an argument list; shell=True is disallowed")
    return subprocess.run(cmd, capture_output=True, text=True, errors="replace", timeout=120, shell=False)


def datadir():
    custom = os.environ.get("RINCAST_DATA_DIR")
    if custom:
        return Path(custom)
    return Path(os.environ.get("LOCALAPPDATA", str(Path.home() / "AppData/Local"))) / "RinCast"


def check_gpu(report):
    r = ps("(Get-CimInstance Win32_VideoController | Select-Object Name,DriverVersion | ConvertTo-Json)")
    gpus = r.stdout.strip()
    try:
        data = json.loads(gpus) if gpus else []
        if isinstance(data, dict):
            data = [data]
        names = [d.get("Name", "?") for d in data]
    except (json.JSONDecodeError, AttributeError):
        names, data = [], []
    joined = " | ".join(names)
    if any(re.search(v, joined, re.I) for v in ("nvidia", "rtx", "gtx")):
        status, hint = "PASS", "NVIDIA GPU present (NVENC available)"
    elif any(re.search(v, joined, re.I) for v in ("amd", "radeon", "rx ")):
        status, hint = "PASS", "AMD GPU present (AMF available)"
    else:
        status, hint = "WARN", "No known discrete GPU vendor found; hardware encoding may fall back to Media Foundation"
    report.append({"check": "gpu", "status": status, "detail": joined or "not detected", "hint": hint})


def check_firewall(report):
    r = sh(["netsh", "advfirewall", "firewall", "show", "rule", "name=all"])
    rules = [ln.strip() for ln in r.stdout.splitlines() if "rincast" in ln.lower()]
    if rules:
        status, hint = "PASS", f"{len(rules)} firewall rule line(s) mention RinCast"
    else:
        status, hint = "WARN", "No RinCast firewall rules found; first launch will prompt or inbound UDP may be blocked"
    report.append({"check": "firewall-rules", "status": status, "detail": "; ".join(rules[:4]) or "none", "hint": hint})

    r = ps("(Get-NetConnectionProfile | Select-Object -First 1 NetworkCategory | ConvertTo-Json)")
    m = re.search(r'"NetworkCategory":\s*"(\w+)"', r.stdout)
    if m and m[1] == "Public":
        report.append({"check": "network-profile", "status": "WARN", "detail": "Public",
                       "hint": "Public profile blocks LAN discovery/inbound; set the network to Private"})
    elif m:
        report.append({"check": "network-profile", "status": "PASS", "detail": m[1], "hint": ""})
    else:
        report.append({"check": "network-profile", "status": "WARN", "detail": "unknown",
                       "hint": "Could not read Get-NetConnectionProfile"})


def check_ports(report):
    r = sh(["netstat", "-ano", "-p", "UDP"])
    if r.returncode != 0:
        report.append({"check": "ports", "status": "FAIL",
                       "detail": f"netstat failed with exit {r.returncode}: {r.stderr.strip()[:200]}",
                       "hint": "Repair the system networking tools before trusting port availability"})
        return
    busy = [p for p in ("38710", "38711", "9945") if re.search(rf"[:.]{p}\s", r.stdout)]
    if busy:
        report.append({"check": "ports", "status": "WARN", "detail": f"occupied: {', '.join(busy)}",
                       "hint": "Another copy may be running, or the OSC port is taken by a tracker app"})
    else:
        report.append({"check": "ports", "status": "PASS", "detail": "38710/38711/9945 free", "hint": ""})


def check_audio(report):
    r = ps("(Get-CimInstance Win32_SoundDevice | Select-Object -ExpandProperty Name)")
    names = r.stdout.strip()
    virtual = [ln for ln in names.splitlines() if re.search(r"rincast|steam streaming|vb-audio|virtual", ln, re.I)]
    if virtual:
        report.append({"check": "audio-devices", "status": "PASS", "detail": "; ".join(virtual),
                       "hint": "virtual audio endpoints present"})
    else:
        report.append({"check": "audio-devices", "status": "WARN", "detail": names[:120] or "none",
                       "hint": "No virtual audio device found; mic passthrough/audio routing needs the streamer's audio setup"})


def check_steamvr(report):
    local_app_data = os.environ.get("LOCALAPPDATA", "").strip()
    if not local_app_data:
        report.append({"check": "steamvr", "status": "WARN", "detail": "LOCALAPPDATA not set; skipped",
                       "hint": "Set LOCALAPPDATA to check openvrpaths.vrpath"})
        return
    vrpath = Path(local_app_data) / "openvr" / "openvrpaths.vrpath"
    if not vrpath.exists():
        report.append({"check": "steamvr", "status": "FAIL", "detail": "openvrpaths.vrpath not found",
                       "hint": "Install SteamVR once so the runtime registers itself"})
        return
    try:
        data = json.loads(vrpath.read_text(encoding="utf-8"))
        runtime = (data.get("runtime") or [""])[0]
        drivers = data.get("drivers") or []
        rincast = [d for d in drivers if "rincast" in d.lower()]
        ok_runtime = Path(runtime).exists() if runtime else False
        if not ok_runtime:
            report.append({"check": "steamvr", "status": "FAIL", "detail": f"runtime path missing: {runtime}",
                           "hint": "Reinstall/repair SteamVR"})
        elif rincast:
            report.append({"check": "steamvr", "status": "PASS", "detail": f"runtime ok, RinCast driver: {rincast[0]}",
                           "hint": ""})
        else:
            report.append({"check": "steamvr", "status": "WARN", "detail": f"runtime ok, RinCast driver NOT registered ({len(drivers)} drivers)",
                           "hint": "Let the streamer register the driver (settings: autoRegisterSteamVrDriver) or run install.ps1"})
    except (json.JSONDecodeError, OSError) as e:
        report.append({"check": "steamvr", "status": "WARN", "detail": f"vrpath unreadable: {e}", "hint": ""})


def check_webview2(report):
    r = sh([
        "reg", "query",
        r"HKLM\SOFTWARE\WOW6432Node\Microsoft\EdgeUpdate\Clients\{F3017226-FE2A-4295-8BDF-00C3A9A7E4C5}",
        "/v", "pv",
    ])
    m = re.search(r"pv\s+REG_SZ\s+(\S+)", r.stdout)
    if m:
        report.append({"check": "webview2", "status": "PASS", "detail": f"runtime pv={m[1]}", "hint": ""})
    else:
        report.append({"check": "webview2", "status": "FAIL",
                       "detail": "WebView2 runtime not found",
                       "hint": "Install from https://go.microsoft.com/fwlink/p/?LinkId=2124703"})


LEGACY_KEYS = ("streamProfile", "autoTune", "profileControlsVideo")


def settings_problems(data):
    """Pure: problems (list[str]) found in a parsed settings.json dict."""
    problems = []
    legacy = [k for k in LEGACY_KEYS if k in data]
    if legacy:
        problems.append(f"legacy keys: {legacy}")
    if isinstance(data.get("vrBitrateMbps"), int) and not 10 <= data["vrBitrateMbps"] <= 500:
        problems.append("out of range: vrBitrateMbps")
    if isinstance(data.get("desktopBitrateMbps"), int) and not 5 <= data["desktopBitrateMbps"] <= 200:
        problems.append("out of range: desktopBitrateMbps")
    return problems


def summarize(report):
    counts = {"pass": 0, "warn": 0, "fail": 0}
    for r in report:
        counts[{"PASS": "pass", "WARN": "warn", "FAIL": "fail"}[r["status"]]] += 1
    return counts


def check_settings(report):
    file = datadir() / "settings.json"
    if not file.exists():
        report.append({"check": "settings.json", "status": "WARN", "detail": f"{file} missing (first run)",
                       "hint": ""})
        return
    try:
        data = json.loads(file.read_text(encoding="utf-8"))
    except (json.JSONDecodeError, OSError) as e:
        report.append({"check": "settings.json", "status": "FAIL", "detail": f"invalid: {e}",
                       "hint": "Delete the file to reset to defaults"})
        return
    problems = settings_problems(data)
    if problems:
        report.append({"check": "settings.json", "status": "WARN", "detail": "; ".join(problems),
                       "hint": "Keys are ignored/clamped on load; clean up or delete the file"})
    else:
        report.append({"check": "settings.json", "status": "PASS", "detail": f"{file.name} valid", "hint": ""})


def selftest():
    """Offline self-test of the pure validation/report helpers (no system probes)."""
    assert settings_problems({"codec": "auto"}) == []
    assert settings_problems({"streamProfile": 1, "autoTune": False}) == \
        ["legacy keys: ['streamProfile', 'autoTune']"]
    assert settings_problems({"vrBitrateMbps": 999}) == ["out of range: vrBitrateMbps"]
    assert settings_problems({"desktopBitrateMbps": 3}) == ["out of range: desktopBitrateMbps"]
    assert settings_problems({"vrBitrateMbps": "auto"}) == []  # the Auto sentinel is a string, not range-checked
    counts = summarize([{"status": "PASS"}, {"status": "WARN"}, {"status": "FAIL"}, {"status": "PASS"}])
    assert counts == {"pass": 2, "warn": 1, "fail": 1}, counts
    old_local = os.environ.pop("LOCALAPPDATA", None)
    try:
        steamvr_report = []
        check_steamvr(steamvr_report)
        assert steamvr_report and steamvr_report[0]["status"] == "WARN", steamvr_report
    finally:
        if old_local is not None:
            os.environ["LOCALAPPDATA"] = old_local
    print("preflight selftest PASS: settings validation, summary accounting")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("--json", type=Path, help="write the report here")
    parser.add_argument("--selftest", action="store_true")
    args = parser.parse_args()
    if args.selftest:
        return selftest()
    report = []
    for check in (check_gpu, check_firewall, check_ports, check_audio,
                  check_steamvr, check_webview2, check_settings):
        try:
            check(report)
        except Exception as e:  # a broken probe must not kill the whole preflight
            report.append({"check": check.__name__, "status": "FAIL", "detail": f"probe error: {e}", "hint": ""})
    for r in report:
        mark = {"PASS": "[PASS]", "WARN": "[WARN]", "FAIL": "[FAIL]"}[r["status"]]
        print(f"{mark} {r['check']:16} {r['detail']}" + (f"\n      hint: {r['hint']}" if r["hint"] else ""))
    bad = sum(1 for r in report if r["status"] == "FAIL")
    warn = sum(1 for r in report if r["status"] == "WARN")
    counts = summarize(report)
    print(f"\n{counts['pass']} pass, {counts['warn']} warn, {counts['fail']} fail (read-only; nothing was changed)")
    if args.json:
        args.json.write_text(json.dumps(report, indent=2), encoding="utf-8")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
