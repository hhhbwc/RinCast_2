#!/usr/bin/env python3
"""
Standalone gate for the r33 multi-source OSC eye-tracking wiring (PC settings model,
app.cpp ConfigureSources/status report, Web UI editor, i18n parity).

This gate is deliberately static-source focused: the round-trip/harness round-trip and
real-DOM save paths are already covered by test-setting-sync.py, test-setting-browser.mjs
and test-setting-intents.mjs. It fails on:
  - OSC source struct/serialization missing or clamped outside 1..65535
  - ConfigureSources not wired to the transport-change path, or sources status not reported
  - UI editor/commit path missing, reset button dropping InvertX/Y, preview state dropping
    recordLogs/logLevel
  - any new i18n key missing from one of the 7 PC language tables

Run: python tools/test-osc-multi-sources.py
"""

import os
import re
import subprocess
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
os.chdir(REPO)

ERRORS = []


def check(cond, message):
    if cond:
        print(f"PASS: {message}")
    else:
        ERRORS.append(message)
        print(f"FAIL: {message}")


def read(rel):
    with open(os.path.join(REPO, rel), "r", encoding="utf-8") as f:
        return f.read()


NEW_KEYS = [
    "video.oscSources",
    "video.oscSourceAdd",
    "video.oscSourceEnabled",
    "video.oscSourceRemove",
    "video.oscSourceSubscribe",
    "video.oscSourceListen",
    "video.oscSourcePriority",
    "video.oscSourceNote",
    # r33 T1.5: editor labels, visible refusals and per-mode status wording.
    "video.oscSourceKind",
    "video.oscSourceAddress",
    "video.oscSourcePort",
    "video.oscSourceLoopbackNote",
    "video.oscSourcePriorityNote",
    "video.oscSourceErrAddress",
    "video.oscSourceErrDupPort",
    "video.oscSourceMax",
    "video.oscSourceSelected",
    "video.oscSourceErrBusy",
    "video.oscSourceErrInvalidAddr",
    "video.oscSourceIdleListen",
    "video.oscSourceIdleSubscribe",
]


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")

    # ---------------- settings.h: model lives in the VR section ----------------
    settings_h = read("pc/streamer/src/settings.h")
    vr_start = settings_h.index("// VR")
    cloud_start = settings_h.index("// Cloud")
    vr_section = settings_h[vr_start:cloud_start]

    check("struct OscEyeSource" in vr_section, "settings.h: OscEyeSource struct nested in Settings VR section")
    check("std::vector<OscEyeSource> oscEyeSources;" in vr_section,
          "settings.h: oscEyeSources vector declared in VR section")
    for field in ("kind", "address", "port", "priority", "enabled"):
        check(field in vr_section, f"settings.h: OscEyeSource field '{field}' present")

    # ---------------- settings.cpp: bidirectional JSON + clamping ----------------
    settings_cpp = read("pc/streamer/src/settings.cpp")
    check('{"oscEyeSources", sources}' in settings_cpp, "settings.cpp: ToJson serializes oscEyeSources")
    check('j.find("oscEyeSources")' in settings_cpp, "settings.cpp: FromJson parses oscEyeSources")
    check("std::clamp(port, 1, 65535)" in settings_cpp, "settings.cpp: source port clamped to 1..65535")
    check('kind != "subscribe" && kind != "listen"' in settings_cpp,
          "settings.cpp: unknown source kind falls back to subscribe")
    check('"listen"' in settings_cpp and '"subscribe"' in settings_cpp,
          "settings.cpp: both transport kinds accepted")
    # r33 T1.5 (D1): malformed values are dropped with a visible log, never rewritten;
    # port/priority go through int64 reads so huge JSON numbers cannot wrap silently.
    check("std::clamp<int64_t>(asI64(*f), 1, 65535)" in settings_cpp,
          "settings.cpp: port clamped through int64 read, immune to get<int> wraparound")
    check("std::clamp<int64_t>(asI64(*f), -1000, 1000)" in settings_cpp,
          "settings.cpp: priority clamped through int64 read")
    check("dropped Subscribe oscEyeSources entry for non-loopback" in settings_cpp,
          "settings.cpp: remote Subscribe dropped + logged instead of rewritten to loopback")
    check("dropped Listen oscEyeSources entry for IPv6" in settings_cpp,
          "settings.cpp: IPv6 Listen dropped + logged instead of rewritten")
    check("dropped oscEyeSources entry with an invalid address" in settings_cpp,
          "settings.cpp: malformed/oversized address dropped + logged")
    check('address = "127.0.0.1"' not in settings_cpp,
          "settings.cpp: silent loopback rewrite removed")
    check('throw std::invalid_argument("invalid setting: oscEyeSources")' in settings_cpp,
          "settings.cpp: ApplyPcSettingsEdit rejects non-array oscEyeSources instead of crashing")

    settings_h_full = settings_h
    check("Subscribe: local loopback" in settings_h_full,
          "settings.h: comment states Subscribe is loopback-only")

    # ---------------- app.cpp: ConfigureSources + sources status report ---------
    app_cpp = read("pc/streamer/src/app.cpp")
    check(app_cpp.count("m_oscEye.ConfigureSources(BuildOscEyeSources(") == 2,
          "app.cpp: ConfigureSources wired at init and on transport change")
    check(app_cpp.count("OscEyeSourcesStatusJson(m_oscEye.SourceStatuses())") == 3,
          "app.cpp: per-source status reported in StateJson, Tick and ApplySettingSideEffects")
    check('changed.contains("oscEyeSources")' in app_cpp,
          "app.cpp: oscEyeSources change rebuilds the OSC transport")
    check(app_cpp.count("SettingsStore::Get().Update(") == 6,
          "app.cpp: SettingsStore::Get().Update( count unchanged at 6")
    check('src.mode = OscTransportMode::Subscribe' in app_cpp and 'src.id = "primary"' in app_cpp,
          "app.cpp: empty source list keeps legacy single Subscribe fallback")
    # r33 T1.5: the per-source status line surfaces every field the UI wording needs.
    for field in ('"unsubscribeCount"', '"bindAttempts"', '"bindCount"', '"lastPacketNs"', '"lastGazeNs"'):
        check(field + ", s." in app_cpp,
              f"app.cpp: OscEyeSourcesStatusJson reports {field}")

    # ---------------- app.js: editor, commit path, P3 fixes --------------------
    app_js = read("pc/streamer/ui/app.js")
    check("function commitOscSources" in app_js, "app.js: commitOscSources defined")
    check('settingIntents.get("oscEyeSources")' in app_js and 'settingIntents.set("oscEyeSources"' in app_js,
          "app.js: editor commits under the oscEyeSources setting key")
    reset_defaults = next((l for l in app_js.splitlines() if "const defaults = {" in l), "")
    check("externalEyeInvertX" in reset_defaults and "externalEyeInvertY" in reset_defaults,
          "app.js: external eye reset button restores InvertX/InvertY")
    check("recordLogs: true" in app_js and "logLevel: 1" in app_js and "oscEyeSources: []" in app_js,
          "app.js: preview mock state carries recordLogs/logLevel/oscEyeSources")
    check("renderOscSourceEditor()" in app_js and "renderOscSourceStatusList()" in app_js,
          "app.js: editor and per-source status list render on the OSC eye page")
    check("lastRenderedOscSourcesKey" in app_js,
          "app.js: unchanged committed config skips editor rebuild on status push")
    check('dataset.oscField' in app_js and "target.focus()" in app_js and "setSelectionRange" in app_js,
          "app.js: focused field keeps focus, unsaved value and caret across status push")
    check("legacyPort.disabled = multi" in app_js,
          "app.js: legacy fallback port disabled when explicit sources are listed")
    check("Number.isInteger(portNum)" in app_js and "Number.isInteger(prioNum)" in app_js,
          "app.js: port/priority accept integers only, mirroring settings.cpp")
    check("[\\x00-\\x20\\x7F]" in app_js,
          "app.js: address strips control/whitespace like settings.cpp")

    # ---------------- app.js: r33 T1.5 visible refusals + focus integrity --------
    check("function settingValueEq" in app_js and "intent.generation !== generation" in app_js,
          "app.js: newer-edit comparison is structural, not identity-only")
    check("settingIntents.get(key) === intent" in app_js,
          "app.js: intent is only deleted when it is still the current one")
    check('if (intent) { intent.value = value; intent.el = null; intent.generation++; }' in app_js,
          "app.js: in-flight editor submits merge into the intent (single flight)")
    check('submitSetting("oscEyeSources");' in app_js.split("function commitOscSources")[1].split("function renderOscSourceEditor")[0],
          "app.js: commitOscSources submits when no intent is in flight")
    check("function oscSourcesError" in app_js and "video.oscSourceErrDupPort" in app_js,
          "app.js: invalid/duplicate-port rows are refused before submit, not silently fixed")
    check("addrInput.maxLength = 64" in app_js and "addrInput.spellcheck = false" in app_js,
          "app.js: address input matches the 64-char settings cap")
    check("addrInput.disabled = true" in app_js and 'src.kind === "subscribe"' in app_js,
          "app.js: subscribe address pinned in the UI instead of rewritten")
    check("if (!next[i]) return;" in app_js and app_js.count("if (!next[i]) return;") >= 5,
          "app.js: change handlers guard stale rows before touching next[i]")
    check("const full = sources.length >= 8;" in app_js and 'if (next.length >= 8) return;' in app_js,
          "app.js: 8-source cap enforced on render and add click")
    check("row.dataset.oscRow" in app_js and "remove.dataset.oscRemove" in app_js,
          "app.js: rows carry positional ids for focus/Remove anchoring")
    check("checked: active.checked" in app_js and "target.checked = !!focus.checked" in app_js,
          "app.js: checkbox focus restore keeps the checked state")
    check("10048" in app_js and "video.oscSourceErrBusy" in app_js,
          "app.js: bind port conflict surfaced as busy wording")
    check("10022" in app_js and "video.oscSourceErrInvalidAddr" in app_js,
          "app.js: bind invalid-address error surfaced in both status lists")
    check('" · selected"' not in app_js and "video.oscSourceSelected" in app_js,
          "app.js: selected marker goes through i18n")
    check("video.oscSourceIdleListen" in app_js and "video.oscSourceIdleSubscribe" in app_js,
          "app.js: idle wording distinguishes listen from subscribe")
    refresh_body = app_js.split("function refreshForLanguage()")[1].split("\n}")[0]
    check('lastRenderedOscSourcesKey = "";' in refresh_body,
          "app.js: language switch invalidates the editor skip-render key")
    for ctrl in ("kindSel", "addrInput", "portInput", "prioInput"):
        check(f'{ctrl}.setAttribute("aria-label"' in app_js,
              f"app.js: {ctrl} has an aria-label")

    # ---------------- app.css: r33 T1.5 editor sizing ---------------------------
    app_css = read("pc/streamer/ui/app.css")
    check("width: 190px" in app_css, "app.css: address field widened past the 15-char IPv4 clip")
    check(".osc-col-name" in app_css, "app.css: column label style present")

    # ---------------- index.html: editor anchors --------------------------------
    index_html = read("pc/streamer/ui/index.html")
    for anchor in ("oscSourceList", "oscSourceAddBtn", "oscSourceStatusList"):
        check(f'id="{anchor}"' in index_html, f"index.html: #{anchor} anchor present")

    # ---------------- i18n.js: new keys in all 7 tables -------------------------
    i18n_text = read("pc/streamer/ui/i18n.js")
    langs = ["en", "zh-CN", "zh-TW", "de", "es", "fr", "ja"]
    for lang in langs:
        pat = r'(?:^|\n)\s*(?:["\']?' + re.escape(lang) + r'["\']?)\s*:\s*\{([\s\S]*?)(?:\n\s*\},?\n)'
        m = re.search(pat, i18n_text)
        check(m is not None, f"i18n.js: language block '{lang}' found")
        if not m:
            continue
        body = m.group(1)
        entries = dict(re.findall(r'"([^"]+)"\s*:\s*"((?:[^"\\]|\\.)*)"', body))
        missing = [k for k in NEW_KEYS if k not in entries]
        check(not missing, f"i18n.js: '{lang}' has all OSC source keys (missing: {missing})")

    # ---------------- JS syntax sanity via node --check -------------------------
    node = os.environ.get("RINCAST_TEST_NODE", "node")
    for rel in ("pc/streamer/ui/app.js", "pc/streamer/ui/i18n.js"):
        try:
            r = subprocess.run([node, "--check", os.path.join(REPO, rel)],
                               capture_output=True, text=True, timeout=60)
            check(r.returncode == 0, f"node --check {rel} (exit {r.returncode}: {r.stderr.strip()})")
        except FileNotFoundError:
            ERRORS.append(f"node not found for --check {rel}")
            print(f"FAIL: node not found for --check {rel}")

    if ERRORS:
        print(f"\nFAIL: {len(ERRORS)} assertion(s) failed")
        sys.exit(1)
    print("\nPASS: multi-source OSC wiring gate green")


if __name__ == "__main__":
    main()
