#!/usr/bin/env python3
"""Joint triage for RinCast PC + headset logs: toggle timeline, fault attribution,
first-failure locator and session health summary.

Inputs are the PC `logs/` directory (streamer.log, hmd-*.log) or individual files.
Output: a terminal summary plus an optional Markdown/JSON report (--out).
Run `--selftest` to validate the analyzer against synthetic logs covering a normal
session, a toggle-triggered rebuild, CJK text, a disconnect and heavy packet loss.
"""
import argparse
import json
import re
import sys
import tempfile
from datetime import datetime
from pathlib import Path

PC_RE = re.compile(r"^(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}) (DEBUG|INFO |WARN |ERROR) (.*)$")
HMD_RE = re.compile(r"^\[(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2}\.\d{3})\] \[([DIWE])\] (.*)$")
LEVELS = {"D": "DEBUG", "I": "INFO", "W": "WARN", "E": "ERROR"}

CHANGE_RE = re.compile(r"^(?:PC|Headset) setting changed: (\S+) = (.*?) -> (.*)$")
LOADED_RE = re.compile(r"^(?:PC|Headset) settings loaded: (\{.*\})$")
INITIAL_RE = re.compile(r"^Headset initial settings: (.*)$")
SOUND_SETTINGS_RE = re.compile(r"^Headset sound settings: (.*)$")
# "CaptureHost pipe is back after N failed connection attempts" contains "failed" but is a
# recovery line; it must not be classified as a severe fault.
RECOVERY_RE = re.compile(r"CaptureHost pipe is back after \d+ failed connection attempts", re.I)

TRIAGE_EVENTS = [
    ("input_refused", re.compile(r"InputInjector: input refused", re.I)),
    ("input_works_again", re.compile(r"InputInjector: input works again", re.I)),
    ("pipe_closed", re.compile(r"CaptureHost pipe closed", re.I)),
    ("ctrl_alt_del", re.compile(r"Ctrl\+Alt\+Del", re.I)),
    ("ime_cannot_read", re.compile(r"Input method: cannot read", re.I)),
    ("hand_flap", re.compile(r"\(a flap\)", re.I)),
]
TEN_SEC_RE = re.compile(r"^(AudioStreamer|MicPlayer|AudioPlayer|MicCapture) 10s:")
LEVEL_NEG_INF_RE = re.compile(r"(?:^|\s)level=-inf(?:\s|$)")
SILENT_LABELS = {
    "AudioStreamer": "PC 声音",
    "MicPlayer": "PC 麦克风",
    "AudioPlayer": "头显扬声器",
    "MicCapture": "头显麦克风",
}

SUBSYSTEMS = [
    ("handshake/auth", r"handshake|token|auth|identity|session key|KDF|approval"),
    ("encoder", r"NVENC|AMF|encoder|Media Foundation|encode|IDR|sliced"),
    ("network/FEC/queue", r"FEC|loss|packet|RTT|queue|bitrate|network|datagram|reconnect|disconnect"),
    ("stale-flush/backpressure", r"stale|flush|backpressure|overflow"),
    ("decoder/fps-wall", r"decode|decoder|MediaCodec|fps wall|frame wall"),
    ("openxr/render", r"OpenXR|xrEndFrame|xrBeginFrame|render|swapchain|OpenGL|GLES"),
    ("audio", r"audio|Opus|mic|speaker|sound"),
    ("frame-gen", r"frame gen|frameGen|interpolat|jello|reject"),
    ("eye/foveation", r"fovea|eye|OSC|gaze"),
]
SEVERE_RE = re.compile(r"disconnect|reconnect|storm|rebuild|restart|failed|failure|timeout|crash|deadlock|leak", re.I)


# The PC runs two encoder streams with independent aims/ceilings (0 = VR, 1 = desktop);
# their log lines interleave, and reading a desktop aim as a VR cut caused two misreads
# during the first device test - so every rate-related line gets an explicit tag.
def stream_tag(msg):
    if re.search(r"stream vr|Stream 0\b", msg, re.I):
        return "[VR] "
    if re.search(r"stream desktop|Stream 1\b", msg, re.I):
        return "[Desktop] "
    return ""


def parse_ts(raw):
    return datetime.strptime(raw[:19], "%Y-%m-%d %H:%M:%S")


def collect_entries(paths):
    """Parse files/directories into merged, time-sorted entries."""
    files = []
    for p in paths:
        if p.is_dir():
            files += sorted(list(p.glob("*.log")))
        elif p.exists():
            files.append(p)
        else:
            print(f"triage: skipping missing path {p}", file=sys.stderr)
    entries = []
    for f in files:
        source = "hmd" if f.name.startswith("hmd-") else Path(f).stem
        for lineno, line in enumerate(f.read_text(encoding="utf-8", errors="replace").splitlines(), 1):
            m = PC_RE.match(line)
            if m:
                msg = m[3].lstrip()
                entries.append({"ts_raw": m[1], "ts": parse_ts(m[1]), "source": source, "file": str(f),
                                "line": lineno, "level": m[2].strip(), "msg": msg, "tag": stream_tag(msg)})
                continue
            m = HMD_RE.match(line)
            if m:
                entries.append({"ts_raw": m[1], "ts": parse_ts(m[1]), "source": source, "file": str(f),
                                "line": lineno, "level": LEVELS[m[2]], "msg": m[3].lstrip(), "tag": ""})
    entries.sort(key=lambda e: e["ts"])
    return entries


def subsystem_of(msg):
    for name, pattern in SUBSYSTEMS:
        if re.search(pattern, msg, re.I):
            return name
    return "other"


def collect_triage_events(entries):
    """Extract input/IME/hand-switch events from fourth-round diagnostic log lines."""
    events = []
    for e in entries:
        for kind, rx in TRIAGE_EVENTS:
            if rx.search(e["msg"]):
                events.append({"kind": kind, "ts_raw": e["ts_raw"], "source": e["source"],
                               "level": e["level"], "msg": e["msg"]})
                break
    return events


def find_silent_runs(entries):
    """Consecutive 10 s audio lines with level=-inf per source/kind (at least 2 lines)."""
    active = {}
    runs = []

    def flush(key):
        cur = active.pop(key, None)
        if cur and cur["lines"] >= 2:
            cur["seconds"] = cur["lines"] * 10
            cur["message"] = f"{cur['label']}连续 {cur['seconds']} 秒无声"
            runs.append(cur)

    for e in entries:
        m = TEN_SEC_RE.match(e["msg"])
        if not m:
            continue
        kind = m.group(1)
        key = (e["source"], kind)
        cur = active.get(key)
        if not LEVEL_NEG_INF_RE.search(e["msg"]):
            if cur:
                flush(key)
            continue
        ts = e["ts"]
        if cur and (ts - cur["last_ts"]).total_seconds() <= 25.0:
            cur["last_ts"] = ts
            cur["end"] = e["ts_raw"]
            cur["lines"] += 1
        else:
            if cur:
                flush(key)
            active[key] = {"source": e["source"], "kind": kind, "label": SILENT_LABELS.get(kind, kind),
                           "start": e["ts_raw"], "end": e["ts_raw"], "last_ts": ts, "lines": 1}
    for key in list(active):
        flush(key)
    runs.sort(key=lambda r: r["start"])
    return runs


def analyze(entries):
    toggles = [{"ts": e["ts"], "ts_raw": e["ts_raw"], "source": e["source"], "text": e["msg"]}
               for e in entries if CHANGE_RE.match(e["msg"]) or LOADED_RE.match(e["msg"])
               or INITIAL_RE.match(e["msg"]) or SOUND_SETTINGS_RE.match(e["msg"])]
    warnings = [e for e in entries if e["level"] in ("WARN", "ERROR")]
    severe = [e for e in warnings if SEVERE_RE.search(e["msg"]) and not RECOVERY_RE.search(e["msg"])]
    events = collect_triage_events(entries)
    silent_runs = find_silent_runs(entries)
    event_counts = {}
    for ev in events:
        event_counts[ev["kind"]] = event_counts.get(ev["kind"], 0) + 1

    by_subsystem = {}
    for e in warnings:
        by_subsystem.setdefault(subsystem_of(e["msg"]), []).append(e)

    first = severe[0] if severe else None
    first_context = []
    if first:
        same_file = [e for e in entries if e["file"] == first["file"]]
        idx = same_file.index(first)
        first_context = same_file[max(0, idx - 5):idx + 6]

    def toggles_before(ts, seconds=10):
        return [t for t in toggles if 0 <= (ts - t["ts"]).total_seconds() <= seconds]

    correlations = [{"ts_raw": e["ts_raw"], "source": e["source"], "msg": e["msg"],
                     "file": e["file"], "line": e["line"], "tag": e.get("tag", ""),
                     "recent_toggles": [t["text"] for t in toggles_before(e["ts"])]}
                    for e in severe]

    span = (entries[-1]["ts"] - entries[0]["ts"]).total_seconds() if entries else 0
    rebuilds = [e for e in entries if re.search(r"rebuild|Restart video|RestartVr|stream\.config", e["msg"], re.I)]
    health = {
        "entries": len(entries),
        "session_seconds": round(span, 1),
        "warnings": len(warnings),
        "severe": len(severe),
        "rebuilds": len(rebuilds),
        "toggles": len([t for t in toggles if CHANGE_RE.match(t["text"])]),
        "events": len(events),
        "event_counts": event_counts,
        "silent_runs": len(silent_runs),
        "top_subsystems": sorted(((k, len(v)) for k, v in by_subsystem.items()),
                                 key=lambda kv: -kv[1]),
    }
    return {"health": health, "toggles": toggles, "warnings": warnings, "severe": severe,
            "events": events, "event_counts": event_counts, "silent_runs": silent_runs,
            "first_failure": first, "first_context": first_context,
            "correlations": correlations[:20]}


def render(report):
    lines = ["== RinCast log triage ==", ""]
    h = report["health"]
    lines.append(f"session: {h['session_seconds']}s, {h['entries']} lines, "
                 f"{h['warnings']} warn/error, {h['severe']} severe, {h['rebuilds']} rebuild(s), "
                 f"{h['toggles']} setting change(s)")
    if h["top_subsystems"]:
        lines.append("subsystems: " + ", ".join(f"{k}={v}" for k, v in h["top_subsystems"][:5]))
    if report.get("event_counts"):
        parts = [f"{k}={v}" for k, v in report["event_counts"].items() if v]
        if parts:
            lines.append("events: " + ", ".join(parts))
    for ev in report.get("events", [])[:50]:
        lines.append(f"  {ev['ts_raw']} {ev['level']} {ev['source']}: {ev['msg'][:160]}")
    if len(report.get("events", [])) > 50:
        lines.append(f"  ... {len(report['events']) - 50} more event line(s)")
    if report.get("silent_runs"):
        lines.append("hints:")
        for r in report["silent_runs"]:
            lines.append(f"  - [{r['source']}] {r['message']} ({r['start']} .. {r['end']}, "
                         f"{r['lines']} x 10s level=-inf)")
    f = report["first_failure"]
    if f:
        lines += ["", f"FIRST FAILURE [{f['ts_raw']}] {f['level']} {f['source']} ({Path(f['file']).name}:{f['line']})",
                  f"  {f.get('tag', '')}{f['msg']}"]
        recent = next((c["recent_toggles"] for c in report["correlations"] if c["ts_raw"] == f["ts_raw"]), [])
        if recent:
            lines.append("  toggles in the 10s before it:")
            lines += [f"    - {t}" for t in recent]
        if report["first_context"]:
            lines.append("  context:")
            lines += [f"    {e['ts_raw']} {e['level']} {e.get('tag', '')}{e['msg'][:120]}" for e in report["first_context"]]
    else:
        lines.append("\nno severe fault signals found")
    return "\n".join(lines)


def selftest():
    """Synthetic logs must produce the expected timeline, attribution and correlation."""
    pc = """2026-11-28 18:00:00 INFO  RinCast Streamer 2.0.0 starting
2026-11-28 18:00:05 INFO  PC settings loaded: {"codec":"auto","audioDevices":"rincast"}
2026-11-28 18:05:00 INFO  Headset connected
2026-11-28 18:10:00 WARN  PC setting changed: encodeScalePct = 0 -> 70
2026-11-28 18:10:02 ERROR VR stream rebuild after encodeScalePct change: NVENC reconfigure
2026-11-28 18:10:03 INFO  VR stream running again
2026-11-28 18:10:05 INFO  Stream 1 latency: clientDec 5.9 ms, queue 0.6 ms, aim 40000 kbps
2026-11-28 18:10:06 INFO  Stream 0 latency: clientDec 6.1 ms, queue 0.7 ms, aim 100000 kbps
2026-11-28 18:20:00 WARN  FEC recovered 12 losses, queue delay p95 40ms
"""
    hmd = """[2026-11-28 18:04:59.100] [I] Headset settings loaded: {"foveaSize":0.4}
[2026-11-28 18:05:00.200] [I] 中文日志：注视点已启用 😀
[2026-11-28 18:09:59.800] [W] Headset setting changed: foveaSize = 0.4 -> 0.25
[2026-11-28 18:10:01.000] [E] OpenXR session lost: reconnecting
[2026-11-28 18:10:04.000] [I] Reconnected after 3s
"""
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        (d / "streamer.log").write_text(pc, encoding="utf-8")
        (d / "hmd-test.log").write_text(hmd, encoding="utf-8")
        entries = collect_entries([d])
        report = analyze(entries)
        cjk = [e for e in entries if "中文日志" in e["msg"]]
    assert cjk and "注视点已启用 😀" in cjk[0]["msg"], "CJK/emoji survived parsing"
    h = report["health"]
    assert h["entries"] == 14, f"merged entries: {h['entries']}"
    # Stream tags: the desktop aim (Stream 1) must never be mistaken for the VR stream.
    tags = {e["msg"]: e["tag"] for e in entries if e.get("tag")}
    assert any("[Desktop]" in t for t in tags.values()) and any("[VR]" in t for t in tags.values()), tags
    desktop_line = next(m for m in tags if "Stream 1" in m)
    assert tags[desktop_line] == "[Desktop] ", tags[desktop_line]
    assert h["toggles"] == 2, f"toggle count: {h['toggles']}"
    assert h["rebuilds"] == 1, f"rebuild count: {h['rebuilds']}"
    f = report["first_failure"]
    assert f and "OpenXR session lost" in f["msg"], f"first failure: {f and f['msg']}"
    corr = next(c for c in report["correlations"] if "rebuild" in c["msg"])
    assert any("encodeScalePct" in t for t in corr["recent_toggles"]), corr["recent_toggles"]
    corr2 = next((c for c in report["correlations"] if "OpenXR session lost" in c["msg"]), None)
    assert corr2 and any("foveaSize" in t for t in corr2["recent_toggles"]), "HMD toggle correlation"
    assert subsystem_of("NVENC reconfigure failed") == "encoder"
    assert subsystem_of("OpenXR session lost") == "openxr/render"
    assert subsystem_of("FEC recovered losses") == "network/FEC/queue"

    # Fourth-round diagnostics: input refusal/recovery, pipe close/recovery, Ctrl+Alt+Del,
    # IME unreadable, hand flap, headset sound-settings snapshot, consecutive silent 10 s lines.
    pc4 = """2026-12-19 01:00:00 INFO  RinCast Streamer 2.2.0 starting
2026-12-19 01:00:01 INFO  Headset sound settings: PC sound to the headset=1, headset microphone to this PC=1
2026-12-19 01:00:02 WARN  InputInjector: input refused (the window in front runs as administrator and does not answer)
2026-12-19 01:00:03 INFO  InputInjector: input works again (a normal window is in front)
2026-12-19 01:00:04 WARN  InputInjector: CaptureHost pipe closed (sending input failed with err=109); held keys and buttons are released
2026-12-19 01:00:05 INFO  InputInjector: CaptureHost pipe is back after 3 failed connection attempts
2026-12-19 01:00:06 WARN  Input method: cannot read the window in front (layout 0804, it is too busy to answer); the headset keeps showing zh native
2026-12-19 01:00:07 INFO  InputInjector: Ctrl+Alt+Del requested; sending it through CaptureHost
2026-12-19 01:00:08 INFO  InputInjector: Ctrl+Alt+Del sent through CaptureHost (reply=0)
2026-12-19 01:00:10 INFO  AudioStreamer 10s: mode=event tx=1000 pkts (192.8 kbps) silent=0/1000 level=-inf clip=0
2026-12-19 01:00:20 INFO  AudioStreamer 10s: mode=event tx=1000 pkts (192.8 kbps) silent=0/1000 level=-inf clip=0
2026-12-19 01:00:30 INFO  AudioStreamer 10s: mode=event tx=1000 pkts (192.8 kbps) silent=0/1000 level=-6.0 dBFS clip=0
"""
    hmd4 = """[2026-12-19 01:00:11.000] [W] OpenXR left hand: its controller came back within 5.0 s of the hand taking over (a flap); from now on the hand must stay tracked 3.0 s
[2026-12-19 01:00:12.000] [I] Keyboard: shortcut win-v sent to the PC (2 keys)
"""
    with tempfile.TemporaryDirectory() as td:
        d = Path(td)
        (d / "streamer.log").write_text(pc4, encoding="utf-8")
        (d / "hmd-round4.log").write_text(hmd4, encoding="utf-8")
        entries4 = collect_entries([d])
        report4 = analyze(entries4)
        rendered4 = render(report4)
    counts4 = report4["event_counts"]
    assert counts4 == {"input_refused": 1, "input_works_again": 1, "pipe_closed": 1,
                       "ctrl_alt_del": 2, "ime_cannot_read": 1, "hand_flap": 1}, counts4
    assert any(t["text"].startswith("Headset sound settings:") for t in report4["toggles"]), report4["toggles"]
    assert not any("pipe is back" in s["msg"] for s in report4["severe"]), "recovery line counted as severe"
    assert report4["silent_runs"] and report4["silent_runs"][0]["seconds"] == 20, report4["silent_runs"]
    for needle in ("PC 声音连续 20 秒无声", "InputInjector: input refused", "Ctrl+Alt+Del sent",
                   "Input method: cannot read", "(a flap)", "events:"):
        assert needle in rendered4, f"render missing {needle!r}:\n{rendered4}"
    print("triage selftest PASS: timeline merge, first-failure, toggle correlation, CJK, subsystems, "
          "input/IME/flap events, pipe recovery whitelist, silent-run hints")
    return 0


def main():
    parser = argparse.ArgumentParser(description=__doc__,
                                     formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("paths", nargs="*", type=Path, help="PC logs dir / log files")
    parser.add_argument("--selftest", action="store_true")
    parser.add_argument("--json", "--out", dest="out", type=Path,
                        help="write the report (JSON) here")
    args = parser.parse_args()
    if args.selftest:
        return selftest()
    paths = args.paths or [Path(os.environ.get("RINCAST_DATA_DIR", "")) / "logs" if os.environ.get("RINCAST_DATA_DIR")
                           else Path.home() / "AppData/Local/RinCast/logs"]
    entries = collect_entries(paths)
    if not entries:
        print("no parseable log lines found", file=sys.stderr)
        return 1
    report = analyze(entries)
    print(render(report))
    if args.out:
        serial = {k: v for k, v in report.items() if k != "first_failure"}
        serial["first_failure"] = report["first_failure"] and {
            "ts": report["first_failure"]["ts_raw"], "level": report["first_failure"]["level"],
            "source": report["first_failure"]["source"], "file": report["first_failure"]["file"],
            "line": report["first_failure"]["line"], "msg": report["first_failure"]["msg"]}
        args.out.write_text(json.dumps(serial, indent=2, default=str), encoding="utf-8")
    return 0


if __name__ == "__main__":
    import os
    sys.exit(main())
