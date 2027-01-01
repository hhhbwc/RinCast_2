#!/usr/bin/env python3
"""Offline gate for the packaging contracts that let r35..r37 ship a stale installer.

History: r34 fixed install.ps1's preflight so an existing flat-layout install folder
(``app.css``, ``rincast\\``, ...) is accepted on upgrade, but the fix lived only in
``pc\\installer\\install.ps1``. Packages were then packed from a stage directory last
refreshed before the fix, via ``-Skip pc`` or a hand-assembled stage, and every
r35..r37 Setup failed at preflight with ``already contains other files (...)``. All
42 offline gates were green at the time: the installer gates extract fragments from
the source file (native-move runtime) or grep source text (staging/rollback/firewall),
and nothing checked what actually goes into the package or that the preflight
whitelist works.

This gate closes that hole with four independent layers:

  1. build-all.ps1 static contracts
       * the stage is refreshed with install.ps1 / uninstall.ps1 / VERSION outside the
         ``-Skip pc`` branch (whenever the stage directory exists);
       * ``-Package`` refuses to pack when the staged scripts differ from the source.
  2. install.ps1 preflight behavior, executed in real Windows PowerShell 5.1:
       * flat legacy layout + sentinel             -> allowed
       * flat legacy layout without sentinel       -> rejected ("already contains other files")
       * legacy layout + sentinel + foreign file   -> rejected, naming the foreign file
       * modern layout + residue/staging dir names -> allowed
  3. package freshness against the source tree
       * the stage directory (default ``dist\\RinCast``, overridable with ``--stage``)
         must hold byte-identical install.ps1 / uninstall.ps1 / VERSION. Run it against
         a release directory before shipping to catch a stale package.
  4. install plan + placement + legacy cleanup, end to end in a throw-away tree, in PS 5.1
       * the real "# 1. Build the plan" loop and the real legacy cleanup block are extracted
         from install.ps1 and run against a fixture package (driver\\...\\driver_rincast.dll,
         four driver json files, ui\\app.js) and a sentinel-bearing install tree with old
         flat leftovers (app.css, Inter.txt, rincast\\old.txt, app.js, index.html, mark.png).
       * every package file must land under $InstallDir\\driver\\... / $InstallDir\\ui\\...
         with the source bytes; pre-existing old copies are overwritten byte-for-byte; deep
         nested package paths are created; the root must have no rincast\\ or app.css; the old
         flat leftovers must be gone; files outside the package plan survive the cleanup.
         (r39 and earlier took $rel relative to the item folder, so the new files went into
         the root and the cleanup - or the next preflight - deleted or rejected them: every
         upgrade kept the old driver and UI.)
  5. New-ProtectedTree reader ACL contracts (r40 regression), static + sandboxed dynamic
       * static: the Admin branch declares the three reader SIDs (BUILTIN\\Users, ALL
         APPLICATION PACKAGES, ALL RESTRICTED APPLICATION PACKAGES) and binds each to a
         ReadAndExecute, inherited ContainerInherit|ObjectInherit Allow ACE.
       * dynamic: the real New-ProtectedTree function is extracted; the SYSTEM / Administrators
         owner ACEs are adapted to the current user SID so the tree can be built by a standard
         (non-elevated) user. A staging dir, a nested subdir and a file are created; the three
         reader ACEs must be inherited by the subdir and the file as Allow ReadAndExecute.
         (r40 shipped without these reader ACEs: files in Program Files ended up admin-only and
         the WebView2 renderer / standard user read ui\\* with ERR_ACCESS_DENIED.)

Exit 0 = pass, 1 = fail. ``--selftest`` proves the gate catches each regression.
"""
from pathlib import Path
import argparse
import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile

REPO = Path(__file__).resolve().parent.parent
INSTALL = REPO / "pc/installer/install.ps1"
UNINSTALL = REPO / "pc/installer/uninstall.ps1"
VERSION = REPO / "VERSION"
BUILD_ALL = REPO / "scripts/build-all.ps1"
DEFAULT_STAGE = REPO / "dist/RinCast"
POWERSHELL = r"C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe"
STAGE_FILES = [("pc/installer/install.ps1", "install.ps1"),
               ("pc/installer/uninstall.ps1", "uninstall.ps1"),
               ("VERSION", "VERSION")]


class ExtractError(Exception):
    pass


# ---------------------------------------------------------------------------
# PowerShell-aware brace matching (single/double quotes, comments, here-strings)
# ---------------------------------------------------------------------------

def _brace_balanced_end(text: str, open_brace: int) -> int:
    """Return index just past the closing brace matching the brace at open_brace."""
    depth = 0
    state = "code"
    line_start = True
    i = open_brace
    n = len(text)
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if line_start and ch == "#" and nxt == ">":
                state = "blockcomment"; i += 2; line_start = False; continue
            if ch == "#":
                state = "linecomment"
            elif ch == "'":
                state = "sq"
            elif ch == '"':
                state = "dq"
            elif ch == "@" and nxt == "'":
                state = "here_sq"; i += 2; line_start = False; continue
            elif ch == "@" and nxt == '"':
                state = "here_dq"; i += 2; line_start = False; continue
            elif ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return i + 1
        elif state == "sq":
            if ch == "'":
                if nxt == "'":
                    i += 2; continue
                state = "code"
        elif state == "dq":
            if ch == "`":
                i += 2; continue
            if ch == '"':
                state = "code"
        elif state == "linecomment":
            if ch == "\n":
                state = "code"
        elif state == "blockcomment":
            if ch == "#" and nxt == ">":
                state = "code"; i += 2; continue
        elif state == "here_sq":
            if line_start and ch == "'" and nxt == "@":
                state = "code"; i += 2; line_start = False; continue
        elif state == "here_dq":
            if line_start and ch == '"' and nxt == "@":
                state = "code"; i += 2; line_start = False; continue
        if ch == "\n":
            line_start = True
        else:
            line_start = False
        i += 1
    return -1


def find_block(text: str, anchor: str, start: int = 0) -> tuple:
    """Locate an ``anchor { ... }`` block at/after start; return (begin, end) indexes."""
    i = text.find(anchor, start)
    if i < 0:
        raise ExtractError(f"anchor not found: {anchor!r}")
    ob = text.find("{", i)
    if ob < 0:
        raise ExtractError(f"opening brace not found for {anchor!r}")
    end = _brace_balanced_end(text, ob)
    if end < 0:
        raise ExtractError(f"braces did not balance for {anchor!r}")
    return i, end


# ---------------------------------------------------------------------------
# Layer 1: build-all.ps1 static contracts
# ---------------------------------------------------------------------------

def check_build_all(text: str) -> list:
    failures = []
    try:
        _, pc_end = find_block(text, "if ($Skip -notcontains 'pc') {")
    except ExtractError as exc:
        return [f"build-all.ps1: {exc}"]
    try:
        r_start, r_end = find_block(text, "if (Test-Path $stage) {", pc_end)
    except ExtractError:
        failures.append("build-all.ps1: no stage refresh block after the -Skip pc branch "
                        "(install.ps1 can ship stale when pc is skipped)")
    else:
        block = text[r_start:r_end]
        for needle in ("pc\\installer\\install.ps1", "pc\\installer\\uninstall.ps1",
                       "$root\\VERSION", "$stage"):
            if needle not in block:
                failures.append(f"build-all.ps1: stage refresh block after -Skip pc does not copy {needle}")
    try:
        rel = text.find("# ---- Release package")
        if rel < 0:
            raise ExtractError("release package section marker not found")
        p_start, p_end = find_block(text, "if ($Package) {", rel)
    except ExtractError as exc:
        failures.append(f"build-all.ps1: {exc}")
    else:
        pkg = text[p_start:p_end]
        for needle in ("pc\\installer\\install.ps1", "$stage\\install.ps1", "Get-FileHash",
                       "Stage is stale"):
            if needle not in pkg:
                failures.append(f"build-all.ps1: -Package block lacks the stage freshness guard ({needle})")
    return failures


# ---------------------------------------------------------------------------
# Layer 2: install.ps1 preflight behavior in real PS 5.1
# ---------------------------------------------------------------------------

# Start at the sentinel computation: $hadSentinel feeds the preflight block and is computed
# just above it in install.ps1, so extracting from the if-block alone would leave it undefined.
PREFLIGHT_ANCHOR = "$sentinel = Join-Path $InstallDir $sentinelName"


def extract_preflight_parts(src: str) -> dict:
    parts = {}
    for name in ("$sentinelName", "$tempSentinelName"):
        m = re.search(r"^" + re.escape(name) + r"\s*=.*$", src, re.M)
        if not m:
            raise ExtractError(f"{name} definition not found")
        parts[name] = m.group(0)
    for name in ("$packageItems", "$legacyItems"):
        m = re.search(re.escape(name) + r"\s*=\s*@\([^)]*\)", src, re.S)
        if not m:
            raise ExtractError(f"{name} array not found")
        parts[name] = m.group(0)
    begin = src.find(PREFLIGHT_ANCHOR)
    if begin < 0:
        raise ExtractError(f"preflight anchor not found: {PREFLIGHT_ANCHOR!r}")
    i = src.find("if (Test-Path -LiteralPath $InstallDir) {", begin)
    if i < 0:
        raise ExtractError("preflight unknown-file if-block not found")
    ob = src.find("{", i)
    end = _brace_balanced_end(src, ob)
    if end < 0:
        raise ExtractError("preflight if-block braces did not balance")
    parts["block"] = src[begin:end]
    return parts


DRIVER = r"""$ErrorActionPreference = 'Stop'
$sentinelName = @@SENTINEL@@
$tempSentinelName = @@TEMP_SENTINEL@@
$packageItems = @@PACKAGE_ITEMS@@
$legacyItems = @@LEGACY_ITEMS@@
$script:installHash = '0123456789ab'

function Invoke-Preflight([string]$InstallDir) {
    try {
@@BLOCK@@
        return 'ALLOW'
    } catch {
        return 'BLOCK|' + ($_.Exception.Message -replace '\s+', ' ')
    }
}

$root = Join-Path $env:TEST_ROOT 'fx'
New-Item -ItemType Directory -Force $root | Out-Null
function New-Fixture([string]$Name, [string[]]$Files) {
    $d = Join-Path $root $Name
    New-Item -ItemType Directory -Force $d | Out-Null
    foreach ($f in $Files) {
        $p = Join-Path $d $f
        if ($f.EndsWith('/')) {
            New-Item -ItemType Directory -Force $p | Out-Null
        } else {
            New-Item -ItemType Directory -Force (Split-Path $p -Parent) | Out-Null
            [IO.File]::WriteAllText($p, 'x')
        }
    }
    return $d
}

$legacyFlat = @('.rincast-install', 'app.css', 'app.js', 'i18n.js', 'index.html', 'mark.png',
                'Inter.txt', 'rincast/OpenVR/bin/win64/driver_rincast.dll')
$modern = @('.rincast-install', 'install.ps1', 'uninstall.ps1', 'VERSION', 'ui/', 'driver/',
            '.rincast-staging-0123456789ab-deadbeef/', 'desktop.ini')

$d1 = New-Fixture 'legacy_with_sentinel' $legacyFlat
Write-Output ("CASE legacy_with_sentinel => " + (Invoke-Preflight $d1))
$d2 = New-Fixture 'legacy_without_sentinel' ($legacyFlat | Where-Object { $_ -ne '.rincast-install' })
Write-Output ("CASE legacy_without_sentinel => " + (Invoke-Preflight $d2))
$d3 = New-Fixture 'legacy_sentinel_foreign' ($legacyFlat + @('my-notes.txt'))
Write-Output ("CASE legacy_sentinel_foreign => " + (Invoke-Preflight $d3))
$d4 = New-Fixture 'modern_with_residue' $modern
Write-Output ("CASE modern_with_residue => " + (Invoke-Preflight $d4))
"""


def run_preflight(src: str) -> tuple:
    """Run the extracted preflight against fixtures. Returns (cases: dict, raw: str)."""
    parts = extract_preflight_parts(src)
    driver = (DRIVER
              .replace("@@SENTINEL@@", parts["$sentinelName"].split("=", 1)[1].strip())
              .replace("@@TEMP_SENTINEL@@", parts["$tempSentinelName"].split("=", 1)[1].strip())
              .replace("@@PACKAGE_ITEMS@@", parts["$packageItems"].split("=", 1)[1].strip())
              .replace("@@LEGACY_ITEMS@@", parts["$legacyItems"].split("=", 1)[1].strip())
              .replace("@@BLOCK@@", parts["block"]))
    workdir = Path(tempfile.mkdtemp(prefix="rincast-pkg-gate-"))
    ps1 = workdir / "preflight.ps1"
    ps1.write_text(driver, encoding="utf-8")
    env = dict(os.environ, TEST_ROOT=str(workdir))
    try:
        proc = subprocess.run(
            [POWERSHELL, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(ps1)],
            capture_output=True, timeout=120, env=env)
    except subprocess.TimeoutExpired:
        return {}, "TIMEOUT"
    except OSError as exc:
        return {}, f"launch failed: {exc}"
    raw = proc.stdout.decode("utf-8", errors="replace") + "\n" + proc.stderr.decode("utf-8", errors="replace")
    cases = {}
    for line in raw.splitlines():
        m = re.match(r"\s*CASE\s+(\S+)\s+=>\s+(.*)$", line)
        if m:
            cases[m.group(1)] = m.group(2).strip()
    return cases, raw


def evaluate_preflight(cases: dict, raw: str) -> list:
    failures = []
    need = ("legacy_with_sentinel", "legacy_without_sentinel",
            "legacy_sentinel_foreign", "modern_with_residue")
    for name in need:
        if name not in cases:
            failures.append(f"preflight case {name} produced no result (raw: {raw.strip()[-400:]})")
    if failures:
        return failures
    if cases["legacy_with_sentinel"] != "ALLOW":
        failures.append("preflight rejects a legacy flat-layout install with sentinel "
                        f"(got {cases['legacy_with_sentinel']})")
    r2 = cases["legacy_without_sentinel"]
    if not (r2.startswith("BLOCK|") and "already contains other files" in r2):
        failures.append("preflight must reject a legacy layout without sentinel "
                        f"(got {r2})")
    r3 = cases["legacy_sentinel_foreign"]
    if not (r3.startswith("BLOCK|") and "my-notes.txt" in r3):
        failures.append("preflight must reject a foreign file even with sentinel and name it "
                        f"(got {r3})")
    if cases["modern_with_residue"] != "ALLOW":
        failures.append("preflight rejects a modern layout with own residue/staging dir "
                        f"(got {cases['modern_with_residue']})")
    return failures


# ---------------------------------------------------------------------------
# Layer 3: stage freshness against the source tree
# ---------------------------------------------------------------------------

def _sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def check_stage(stage: Path) -> list:
    failures = []
    for src_rel, stage_name in STAGE_FILES:
        src = REPO / src_rel
        dst = stage / stage_name
        if not dst.exists():
            failures.append(f"stage {dst} is missing (source: {src})")
            continue
        if _sha256(src) != _sha256(dst):
            failures.append(f"stage is stale: {dst} differs from {src} "
                            f"(repack from a freshly built stage)")
    return failures


# ---------------------------------------------------------------------------
# Layer 4: install plan + placement + legacy cleanup, end to end in a sandbox (PS 5.1)
# ---------------------------------------------------------------------------
# r39 and earlier computed $rel relative to the item folder: driver\... became rincast\... and
# ui\app.js became app.css in the install root; the legacy cleanup below then deleted those
# same files as flat-layout leftovers. This layer runs the real plan loop and the real cleanup
# block against a throw-away package / install pair and checks where every file ends up.

PLAN_ANCHOR = "# 1. Build the plan: every file this package places, relative to $InstallDir."
STAGE_ANCHOR = "# 2. Stage everything to a same-volume tree"
COMMITTED_ANCHOR = "$script:fileInstallCommitted = $true"

SANDBOX_PACKAGE_FILES = [
    "driver/rincast/bin/win64/driver_rincast.dll",
    "driver/rincast/resources/input/rincast_hand_profile.json",
    "driver/rincast/resources/input/rincast_hand_remapping.json",
    "driver/rincast/resources/input/vrchat_bindings_rincast_hand.json",
    "driver/rincast/resources/input/vrcompositor_bindings_rincast_hand.json",
    "driver/rincast/resources/input/deep/nested/extra_profile.json",
    "ui/app.js",
]
# Old flat-layout leftovers every upgrade is allowed to reclaim (sentinel present).
SANDBOX_LEGACY_LEFTOVERS = ["app.css", "app.js", "i18n.js", "index.html", "mark.png",
                            "rincast", "Inter.txt"]
# Files that belong to a previous install but are outside the new package plan must survive
# the legacy cleanup (the cleanup only touches the exact legacyItems names under the sentinel).
SANDBOX_PRESERVED_FILES = ["driver/rincast/extra/keep.txt"]


def extract_plan_block(src: str) -> str:
    i = src.find(PLAN_ANCHOR)
    j = src.find(STAGE_ANCHOR, i + len(PLAN_ANCHOR)) if i >= 0 else -1
    if i < 0 or j < 0:
        raise ExtractError("install.ps1 plan block anchors not found")
    return src[i:j]


def extract_legacy_cleanup_block(src: str) -> str:
    k = src.find(COMMITTED_ANCHOR)
    if k < 0:
        raise ExtractError("install.ps1 fileInstallCommitted anchor not found")
    begin, end = find_block(src, "if ($hadSentinel) {", k)
    return src[begin:end]


def extract_function(src: str, name: str) -> str:
    m = re.search(r"^function\s+" + re.escape(name) + r"\b", src, re.M)
    if not m:
        raise ExtractError(f"function {name} not found in install.ps1")
    ob = src.find("{", m.end())
    end = _brace_balanced_end(src, ob) if ob >= 0 else -1
    if end < 0:
        raise ExtractError(f"function {name} braces did not balance")
    return src[m.start():end]


SANDBOX = r"""$ErrorActionPreference = 'Stop'
$packageItems = @@PACKAGE_ITEMS@@
$legacyItems = @@LEGACY_ITEMS@@
function Step($text) {}
function Warn($text) { Write-Output ("WARN|" + $text) }
@@ASSERT_FN@@
@@REMOVE_FN@@

$source = Join-Path $env:TEST_ROOT 'pkg'
$InstallDir = Join-Path $env:TEST_ROOT 'install'
$isAdmin = $false
$hadSentinel = $true
$script:installHash = '0123456789ab'

$plan = @()
@@PLAN@@

Write-Output ("PLAN_COUNT " + $plan.Count)
foreach ($e in $plan) { Write-Output ("PLAN|" + $e.Rel) }

# Place the plan the way the installer's replace loop does: same target paths.
foreach ($entry in $plan) {
    $target = Join-Path $InstallDir $entry.Rel
    $parent = Split-Path -Parent $target
    if (-not (Test-Path -LiteralPath $parent)) { [System.IO.Directory]::CreateDirectory($parent) | Out-Null }
    Copy-Item -LiteralPath $entry.Source -Destination $target -Force -ErrorAction Stop
}

@@CLEANUP@@

# --- reparse-point negative case (P2-5) -----------------------------------
# A directory junction is creatable by standard users without admin, exactly the
# primitive an attacker would plant under the install tree. Assert-NoReparseChain
# must refuse a target whose parent chain crosses it, must still pass plain paths,
# and Remove-TreeNoFollow must unlink the junction without touching outside data.
$outside = Join-Path $env:TEST_ROOT 'outside'
[System.IO.Directory]::CreateDirectory($outside) | Out-Null
[System.IO.File]::WriteAllText((Join-Path $outside 'keep.txt'), 'outside data')
$probe = Join-Path $InstallDir '_reparse_probe'
[System.IO.Directory]::CreateDirectory($probe) | Out-Null
$junction = Join-Path $probe 'link'
New-Item -ItemType Junction -Path $junction -Target $outside | Out-Null
try {
    Assert-NoReparseChain (Join-Path $junction 'payload.bin') $InstallDir
    Write-Output 'JUNCTION_ASSERT_MISSED'
} catch { Write-Output 'JUNCTION_ASSERT_BLOCKED' }
try {
    Assert-NoReparseChain (Join-Path $InstallDir 'ui\app.js') $InstallDir
    Write-Output 'PLAIN_ASSERT_PASSED'
} catch { Write-Output 'PLAIN_ASSERT_BLOCKED' }
Remove-TreeNoFollow $probe
if (-not (Test-Path -LiteralPath $junction) -and
        -not (Test-Path -LiteralPath $probe) -and
        (Test-Path -LiteralPath (Join-Path $outside 'keep.txt'))) {
    Write-Output 'JUNCTION_UNLINKED_NOFOLLOW'
} else {
    Write-Output 'JUNCTION_CLEANUP_BAD'
}
Write-Output 'SANDBOX_DONE'
"""


def run_sandbox(src: str):
    """Run the real plan loop, a plain placement, and the real legacy cleanup in PS 5.1.

    Returns (workdir, raw, done) where workdir holds pkg/ and install/; None workdir when the
    script could not be assembled (the caller then reports the failure).
    """
    parts = extract_preflight_parts(src)  # supplies $packageItems / $legacyItems definitions
    driver = (SANDBOX
              .replace("@@PACKAGE_ITEMS@@", parts["$packageItems"].split("=", 1)[1].strip())
              .replace("@@LEGACY_ITEMS@@", parts["$legacyItems"].split("=", 1)[1].strip())
              .replace("@@ASSERT_FN@@", extract_function(src, "Assert-NoReparseChain"))
              .replace("@@REMOVE_FN@@", extract_function(src, "Remove-TreeNoFollow"))
              .replace("@@PLAN@@", extract_plan_block(src))
              .replace("@@CLEANUP@@", extract_legacy_cleanup_block(src)))
    workdir = Path(tempfile.mkdtemp(prefix="rincast-pkg-sandbox-"))
    pkg = workdir / "pkg"
    inst = workdir / "install"
    for i, rel in enumerate(SANDBOX_PACKAGE_FILES):
        p = pkg / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_bytes(f"new-package-file-{i}-{rel}".encode("utf-8"))
    inst.mkdir(parents=True)
    (inst / ".rincast-install").write_bytes(b"sentinel")
    (inst / "app.css").write_bytes(b"old flat app.css")
    (inst / "Inter.txt").write_bytes(b"old flat license")
    (inst / "app.js").write_bytes(b"old flat app.js")
    (inst / "index.html").write_bytes(b"old flat index.html")
    (inst / "mark.png").write_bytes(b"old flat mark.png")
    (inst / "rincast" / "old").mkdir(parents=True)
    (inst / "rincast" / "old" / "old.txt").write_bytes(b"old flat driver tree")
    old_drv = inst / "driver/rincast/bin/win64/driver_rincast.dll"
    old_drv.parent.mkdir(parents=True)
    old_drv.write_bytes(b"old driver dll")
    old_ui = inst / "ui/app.js"
    old_ui.parent.mkdir(parents=True, exist_ok=True)
    old_ui.write_bytes(b"old flat ui app.js")
    preserved = inst / SANDBOX_PRESERVED_FILES[0]
    preserved.parent.mkdir(parents=True)
    preserved.write_bytes(b"kept across upgrade")
    ps1 = workdir / "sandbox.ps1"
    ps1.write_text(driver, encoding="utf-8")
    env = dict(os.environ, TEST_ROOT=str(workdir))
    try:
        proc = subprocess.run(
            [POWERSHELL, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(ps1)],
            capture_output=True, timeout=120, env=env)
    except subprocess.TimeoutExpired:
        return workdir, "TIMEOUT", False
    except OSError as exc:
        return workdir, f"launch failed: {exc}", False
    raw = proc.stdout.decode("utf-8", errors="replace") + "\n" + proc.stderr.decode("utf-8", errors="replace")
    return workdir, raw, "SANDBOX_DONE" in raw


def evaluate_sandbox(workdir: Path, raw: str, done: bool) -> list:
    failures = []
    if not done:
        return [f"sandbox install run did not finish (raw tail: {raw.strip()[-500:]})"]
    inst = workdir / "install"
    pkg = workdir / "pkg"
    for rel in SANDBOX_PACKAGE_FILES:
        dst = inst / rel
        if not dst.exists():
            failures.append(f"plan places {rel} in the wrong location (missing at {dst})")
        elif _sha256(dst) != _sha256(pkg / rel):
            failures.append(f"{rel} placed with the wrong bytes (pre-existing old copy was not overwritten)")
    # Wrongly rooted files (the old bug) either sit in the root or were deleted by the cleanup;
    # the old flat leftovers must be reclaimed in any case.
    for stray in SANDBOX_LEGACY_LEFTOVERS:
        if (inst / stray).exists():
            failures.append(f"legacy root leftover '{stray}' still present after cleanup")
    # Files outside the package plan that belonged to a prior install must not be reclaimed by
    # the legacy cleanup (it only touches the exact legacyItems names).
    for rel in SANDBOX_PRESERVED_FILES:
        kept = inst / rel
        if not kept.exists():
            failures.append(f"non-package file {rel} was wrongly deleted by the legacy cleanup")
    # Reparse negative case: the junction parent must be refused, plain paths must
    # pass, and the no-follow cleanup must unlink the junction leaving outside data intact.
    if "JUNCTION_ASSERT_BLOCKED" not in raw:
        failures.append("Assert-NoReparseChain did not refuse a target under a junction "
                        "(JUNCTION_ASSERT_BLOCKED missing from sandbox output)")
    if "PLAIN_ASSERT_PASSED" not in raw:
        failures.append("Assert-NoReparseChain wrongly refused a plain install path "
                        "(PLAIN_ASSERT_PASSED missing from sandbox output)")
    if "JUNCTION_UNLINKED_NOFOLLOW" not in raw:
        failures.append("Remove-TreeNoFollow failed the junction no-follow case "
                        "(JUNCTION_UNLINKED_NOFOLLOW missing from sandbox output)")
    return failures


# ---------------------------------------------------------------------------
# Layer 5: New-ProtectedTree reader ACL contracts (r40 regression)
# ---------------------------------------------------------------------------
# r40 shipped without the reader ACEs in the Admin branch: files staged into the Program Files
# tree ended up admin-only, so the standard user / WebView2 renderer reading ui\* hit
# ERR_ACCESS_DENIED. This layer checks the three reader SIDs are declared and bound to an RX
# inherited Allow ACE statically, then builds the real tree in a sandboxed standard-user run.

PT_READER_SIDS = ("S-1-5-32-545", "S-1-15-2-1", "S-1-15-2-2")
PT_READER_LABELS = {
    "S-1-5-32-545": "BUILTIN\\Users",
    "S-1-15-2-1": "ALL APPLICATION PACKAGES",
    "S-1-15-2-2": "ALL RESTRICTED APPLICATION PACKAGES",
}

# FileSystemRights tokens that grant writing capability. An ACE carrying any of
# these is a writer; in New-ProtectedTree only $sysSid/$admSid may hold them.
PT_WRITING_RIGHT_TOKENS = (
    "FullControl", "Modify", "WriteData", "AppendData", "WriteExtendedAttributes",
    "WriteAttributes", "Write", "DeleteSubdirectoriesAndFiles", "Delete",
    "ChangePermissions", "WritePermissions", "TakeOwnership",
)


def _split_top_level_args(s: str) -> list:
    """Split a PowerShell argument list body on top-level commas (paren-aware)."""
    parts, buf, depth = [], [], 0
    for ch in s:
        if ch == "(":
            depth += 1
        elif ch == ")":
            depth -= 1
        if ch == "," and depth == 0:
            parts.append("".join(buf))
            buf = []
        else:
            buf.append(ch)
    parts.append("".join(buf))
    return parts


def check_protected_tree_static(src: str) -> list:
    failures = []
    try:
        fn = extract_function(src, "New-ProtectedTree")
    except ExtractError as exc:
        return [f"New-ProtectedTree: {exc}"]

    m = re.search(r"\$readerSids\s*=\s*@\(", fn)
    if not m:
        failures.append("New-ProtectedTree: $readerSids array not found "
                        "(the reader SIDs for standard users / app containers are not declared)")
    else:
        start = m.end()
        depth, i = 1, start
        while i < len(fn) and depth:
            if fn[i] == "(":
                depth += 1
            elif fn[i] == ")":
                depth -= 1
            i += 1
        arr = fn[start:i - 1] if depth == 0 else ""
        if "$usersSid" not in arr:
            failures.append("New-ProtectedTree: $usersSid (BUILTIN\\Users) not listed in "
                            "$readerSids; staged files would end up admin-only (r40 regression)")
        if not re.search(r"\$usersSid\s*=\s*.*'S-1-5-32-545'.*", fn):
            failures.append("New-ProtectedTree: $usersSid not bound to S-1-5-32-545 "
                            "(BUILTIN\\Users)")
        for sid in ("S-1-15-2-1", "S-1-15-2-2"):
            if sid not in arr:
                failures.append(
                    f"New-ProtectedTree: reader SID {sid} ({PT_READER_LABELS[sid]}) missing "
                    "from $readerSids; staged files would end up admin-only (r40 regression)")

    m_inh = re.search(r"\$inherit\s*=\s*.*", fn)
    if not m_inh:
        failures.append("New-ProtectedTree: $inherit flag definition not found")
    else:
        inh = m_inh.group(0)
        for flag in ("ContainerInherit", "ObjectInherit"):
            if flag not in inh:
                failures.append(
                    f"New-ProtectedTree: $inherit missing {flag}; reader ACEs would not "
                    "propagate to child directories and files")

    m_loop = re.search(r"foreach\s*\(\s*\$sid\s+in\s+\$readerSids\s*\)", fn)
    if not m_loop:
        failures.append("New-ProtectedTree: reader foreach loop not found")
    else:
        ob = fn.find("{", m_loop.end())
        end = _brace_balanced_end(fn, ob) if ob >= 0 else -1
        body = fn[ob + 1:end - 1] if end > 0 else ""
        for token, label in (("ReadAndExecute", "ReadAndExecute rights"),
                             ("AccessControlType]::Allow", "Allow access type")):
            if token not in body:
                failures.append(f"New-ProtectedTree: reader ACE rule lacks {label}")
        if "FullControl" in body:
            failures.append("New-ProtectedTree: reader ACE grants FullControl instead of "
                            "ReadAndExecute")

    # Writer-ACE lockdown: only the SYSTEM and Administrators identities may carry
    # writing rights (they legitimately hold FullControl). Any other identity in an
    # AddAccessRule call — a reader loop SID, a hardcoded foreign SID, or a new token
    # — must stay read-only, so a staged tree can never gain an unprivileged writer.
    failures += _check_writer_aces(fn, "New-ProtectedTree")

    # ReplaceFileW keeps the old target's DACL. Every packaged target must therefore be
    # canonicalized after placement and checked for reader access, not just write protection.
    try:
        installed_fn = extract_function(src, "New-InstalledFileAcl")
        for sid in PT_READER_SIDS:
            if sid not in installed_fn:
                failures.append(f"New-InstalledFileAcl: missing reader SID {sid}")
        if "SetAccessRuleProtection($true, $false)" not in installed_fn:
            failures.append("New-InstalledFileAcl: inherited/explicit legacy ACEs must be removed")
        failures += _check_writer_aces(installed_fn, "New-InstalledFileAcl")
        assert_fn = extract_function(src, "Assert-InstalledFileReadAcl")
        for sid in PT_READER_SIDS:
            if sid not in assert_fn:
                failures.append(f"Assert-InstalledFileReadAcl: missing read check for {sid}")
    except ExtractError as exc:
        failures.append(f"post-replacement file ACL helpers: {exc}")
    if "Set-AdminOnlyAclWithTakeown $entry.Target (New-InstalledFileAcl)" not in src:
        failures.append("install.ps1: packaged files are not canonicalized after placement")
    if "Assert-InstalledFileReadAcl $entry.Target" not in src:
        failures.append("install.ps1: packaged files lack post-install read ACL validation")

    # Widen the writer-ACE lockdown to every other ACL construction in install.ps1
    # (e.g. Write-InstallServiceState). Admin-only state files need not declare
    # reader ACEs, but they still must not hand write bits to non-admin SIDs.
    fn_start = src.find(fn) if fn else -1
    for call in re.finditer(r"FileSystemAccessRule\]::new\(", src):
        if fn_start >= 0 and fn_start <= call.start() < fn_start + len(fn):
            continue
        failures += _check_writer_aces(src, "install.ps1", only_call=call)
    return failures


def _check_writer_aces(scope: str, label: str, only_call=None) -> list:
    failures = []
    calls = ([only_call] if only_call is not None
             else list(re.finditer(r"FileSystemAccessRule\]::new\(", scope)))
    for call in calls:
        start = call.end()
        depth, i = 1, start
        while i < len(scope) and depth:
            if scope[i] == "(":
                depth += 1
            elif scope[i] == ")":
                depth -= 1
            i += 1
        if depth != 0:
            failures.append(f"{label}: unbalanced FileSystemAccessRule call")
            continue
        args = _split_top_level_args(scope[start:i - 1])
        if len(args) < 2:
            failures.append(f"{label}: FileSystemAccessRule call lacks identity/rights args")
            continue
        ident, rights = args[0], args[1]
        if "$sysSid" in ident or "$admSid" in ident:
            continue
        offending = [tok for tok in PT_WRITING_RIGHT_TOKENS if tok in rights]
        if offending:
            failures.append(
                "%s: non-admin identity '%s' granted writing right(s) %s; "
                "only $sysSid/$admSid may hold FullControl/write bits (reader ACEs must "
                "stay ReadAndExecute)" % (label, ident.strip(), ", ".join(offending)))
    return failures


def _adapt_protected_tree_for_sandbox(fn: str) -> str:
    # A standard (non-elevated) user cannot take ownership of / grant Administrators ACEs; bind
    # the SYSTEM and Administrators owner ACEs to the current user SID so the extracted function
    # can build its staging tree under the sandbox. Reader ACEs are left exactly as declared.
    return (fn.replace("'S-1-5-18'", "$sandboxOwnerSid")
              .replace("'S-1-5-32-544'", "$sandboxOwnerSid"))


def _drop_reader_sid_line(text: str, sid_line: str) -> str:
    """Remove one $readerSids array line; drop a now-trailing comma PowerShell rejects.

    Both substitutions are scoped to the array literal itself: the trailing-comma
    sweep used to run over the whole install.ps1 and could clip commas off
    unrelated lines (review P2).
    """
    m = re.search(r"\$readerSids = @\(", text)
    if not m:
        raise ExtractError("$readerSids array literal not found in install.ps1")
    close = text.index("\n        )", m.end()) + len("\n        )")
    arr = text[m.start():close]
    arr = re.sub(r"^\s*" + re.escape(sid_line) + r".*$", "", arr, flags=re.M)
    arr = re.sub(r",[^\n]*(\r?\n\s*\))", r"\1", arr)
    return text[:m.start()] + arr + text[close:]


PT_SANDBOX = r"""$ErrorActionPreference = 'Stop'
$sandboxOwnerSid = [Security.Principal.WindowsIdentity]::GetCurrent().User
@@FUNCTION@@
@@INSTALLED_ACL@@
@@ASSERT_READ@@

$root = Join-Path $env:TEST_ROOT 'tree'
New-ProtectedTree $root $true

$childDir = Join-Path $root 'a\b'
New-Item -ItemType Directory -Force -Path $childDir | Out-Null
$childFile = Join-Path $childDir 'app.js'
[IO.File]::WriteAllText($childFile, 'x')

# Simulate an upgrade target left with a legacy owner-only DACL, then apply the real
# post-ReplaceFileW repair and reader validation.
$legacyAcl = [Security.AccessControl.FileSecurity]::new()
$legacyAcl.SetOwner($sandboxOwnerSid)
$legacyAcl.SetAccessRuleProtection($true, $false)
$legacyAcl.AddAccessRule([Security.AccessControl.FileSystemAccessRule]::new(
    $sandboxOwnerSid, [Security.AccessControl.FileSystemRights]::FullControl,
    [Security.AccessControl.AccessControlType]::Allow))
Set-Acl -LiteralPath $childFile -AclObject $legacyAcl
[IO.FileInfo]::new($childFile).SetAccessControl((New-InstalledFileAcl))
Assert-InstalledFileReadAcl $childFile

$targets = @(
    $root,
    $childDir,
    $childFile
)

foreach ($t in $targets) { Write-Output ("TARGET|" + $t) }
foreach ($t in $targets) {
    $acl = $null
    if (Test-Path -LiteralPath $t -PathType Container) {
        $acl = ([System.IO.DirectoryInfo]$t).GetAccessControl()
    } else {
        $acl = ([System.IO.FileInfo]$t).GetAccessControl()
    }
    # SDDL keeps the raw SID tokens: IdentityReference.Translate() fails for app-package SIDs
    # on localized systems, so name-based matching would miss those ACEs.
    Write-Output ("SDDL|" + $t + "|" + $acl.GetSecurityDescriptorSddlForm("All"))
}
Write-Output 'PT_SANDBOX_DONE'
"""


def run_protected_tree_sandbox(src: str):
    """Build the real New-ProtectedTree tree as a standard user in a throw-away directory.

    Returns (workdir, raw, done). workdir is None only when the function could not be
    extracted; the caller then reports the extraction failure.
    """
    fn = extract_function(src, "New-ProtectedTree")
    adapted = _adapt_protected_tree_for_sandbox(fn)
    installed_acl = _adapt_protected_tree_for_sandbox(extract_function(src, "New-InstalledFileAcl"))
    assert_read = extract_function(src, "Assert-InstalledFileReadAcl")
    driver = (PT_SANDBOX.replace("@@FUNCTION@@", adapted)
                        .replace("@@INSTALLED_ACL@@", installed_acl)
                        .replace("@@ASSERT_READ@@", assert_read))
    workdir = Path(tempfile.mkdtemp(prefix="rincast-pt-sandbox-"))
    ps1 = workdir / "pt.ps1"
    ps1.write_text(driver, encoding="utf-8")
    env = dict(os.environ, TEST_ROOT=str(workdir))
    try:
        proc = subprocess.run(
            [POWERSHELL, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(ps1)],
            capture_output=True, timeout=120, env=env)
    except subprocess.TimeoutExpired:
        return workdir, "TIMEOUT", False
    except OSError as exc:
        return workdir, f"launch failed: {exc}", False
    raw = proc.stdout.decode("utf-8", errors="replace") + "\n" + proc.stderr.decode("utf-8", errors="replace")
    return workdir, raw, "PT_SANDBOX_DONE" in raw


# SDDL ACE: (aceType;aceFlags;rights;objectSid;inheritSid;sid)
PT_ACE_RE = re.compile(r"\(([A-Z0-9]+);([^;]*);([^;]*);([^;]*);([^;]*);([^)]*)\)")
# Well-known SID abbreviations SDDL writes instead of the raw SID token.
PT_SID_ALIASES = {
    "BU": "S-1-5-32-545",
    "AC": "S-1-15-2-1",
    "S-1-15-2-1": "S-1-15-2-1",
    "S-1-15-2-2": "S-1-15-2-2",
}
# Symbolic SDDL rights tokens Windows emits instead of hex: GetSecurityDescriptorSddlForm
# writes FullControl as 'FA' (observed in baseline sandbox output), not '0x1f01ff'.
PT_SYMBOLIC_RIGHTS = {
    "FA": 0x1F01FF,      # Full access
    "FR": 0x120089,      # File read
    "FW": 0x120116,      # File write
    "FX": 0x1200A0,      # File execute
    "GA": 0x10000000,    # GENERIC_ALL
    "GR": 0x80000000,    # GENERIC_READ
    "GW": 0x40000000,    # GENERIC_WRITE
    "GX": 0x20000000,    # GENERIC_EXECUTE
}
# FileSystemRights bits: read/execute vs write/delete (Synchronize and ReadPermissions ignored).
PT_READ_BITS = 0x1 | 0x20 | 0x8 | 0x80          # ReadData, ExecuteFile, ReadEA, ReadAttributes
PT_WRITE_BITS = (0x2 | 0x4 | 0x10 | 0x100 | 0x40 | 0x10000 | 0x40000 | 0x80000
                 | 0x10000000 | 0x40000000)      # + GENERIC_ALL / GENERIC_WRITE


def _parse_sddl_rights(field: str):
    """Return FileSystemRights bitmask, or None when the SDDL token is unrecognized.

    Recognizes symbolic tokens (FA/GA/GW/...), 0x-prefixed hex and bare hex masks.
    Never returns 0 for unknown input so callers cannot silently skip rights checks.
    """
    tok = field.strip().upper()
    if tok in PT_SYMBOLIC_RIGHTS:
        return PT_SYMBOLIC_RIGHTS[tok]
    if tok.startswith("0X"):
        try:
            return int(tok, 16)
        except ValueError:
            return None
    if tok and all(ch in "0123456789ABCDEF" for ch in tok):
        return int(tok, 16)
    return None


def _resolve_sddl_sid(raw_sid: str) -> str:
    sid = raw_sid.strip().upper()
    return PT_SID_ALIASES.get(sid, sid)


def evaluate_protected_tree_sandbox(workdir: Path, raw: str, done: bool) -> list:
    failures = []
    if not done:
        return [f"protected-tree sandbox did not finish (raw tail: {raw.strip()[-500:]})"]
    targets = [ln.split("|", 1)[1] for ln in raw.splitlines() if ln.strip().startswith("TARGET|")]
    sddls = {}
    for line in raw.splitlines():
        line = line.strip()
        if line.startswith("SDDL|"):
            _, path, sddl = line.split("|", 2)
            sddls[path] = sddl
    # In the sandbox SYSTEM/Administrators are bound to the current user SID, which
    # becomes the DACL owner; only those admin-equivalent SIDs may hold write bits.
    allowed_writer_sids = {"S-1-5-18", "S-1-5-32-544"}
    for sddl in sddls.values():
        m_owner = re.search(r"O:(S-[0-9-]+)", sddl, re.I)
        if m_owner:
            allowed_writer_sids.add(_resolve_sddl_sid(m_owner.group(1)))

    for idx, path in enumerate(targets):
        if path not in sddls:
            failures.append(f"protected-tree sandbox produced no SDDL record for {path}")
            continue
        aces = PT_ACE_RE.findall(sddls[path])
        is_root = idx == 0
        for sid in PT_READER_SIDS:
            tag = f"reader SID {sid} ({PT_READER_LABELS.get(sid, sid)}) on {path}"
            match = [a for a in aces if _resolve_sddl_sid(a[5]) == sid.upper()]
            if not match:
                failures.append(f"{tag}: ACE missing")
                continue
            for ace in match:
                atype, flags, rights = ace[0], ace[1], ace[2]
                if atype != "A":
                    failures.append(f"{tag}: ACE type {atype} (not Allow)")
                    continue
                r = _parse_sddl_rights(rights)
                if r is None:
                    failures.append(f"{tag}: unparseable SDDL rights field '{rights}'")
                    continue
                if (r & PT_READ_BITS) != PT_READ_BITS:
                    failures.append(f"{tag}: ACE lacks ReadAndExecute (rights {rights})")
                if (r & PT_WRITE_BITS) != 0:
                    failures.append(f"{tag}: ACE grants write/delete bits (rights {rights})")
                if is_root and ("CI" not in flags or "OI" not in flags):
                    failures.append(f"{tag}: inheritance flags are {flags} (need CI|OI)")
        for ace in aces:
            if ace[0] != "A":
                continue
            ace_sid = _resolve_sddl_sid(ace[5])
            if ace_sid in allowed_writer_sids:
                continue
            r = _parse_sddl_rights(ace[2])
            if r is not None and (r & PT_WRITE_BITS) != 0:
                failures.append(f"{path}: non-owner SID {ace_sid} granted write/delete rights "
                                f"({ace[2]}) in sandbox DACL")
    return failures


# ---------------------------------------------------------------------------
# Runner
# ---------------------------------------------------------------------------

def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--stage", type=Path, default=DEFAULT_STAGE,
                        help="stage/package directory to check freshness against (default: dist\\RinCast)")
    parser.add_argument("--selftest", action="store_true",
                        help="verify the gate catches each known regression")
    args = parser.parse_args()

    if args.selftest:
        return selftest()

    failures = []
    try:
        build_text = BUILD_ALL.read_text(encoding="utf-8", errors="replace")
        failures += check_build_all(build_text)
    except OSError as exc:
        failures.append(f"cannot read build-all.ps1: {exc}")

    try:
        install_text = INSTALL.read_text(encoding="utf-8", errors="replace")
        cases, raw = run_preflight(install_text)
        failures += evaluate_preflight(cases, raw)
    except ExtractError as exc:
        failures.append(f"install.ps1 extraction failed: {exc}")
        install_text = ""

    if install_text:
        try:
            workdir, raw, done = run_sandbox(install_text)
            failures += evaluate_sandbox(workdir, raw, done)
        except ExtractError as exc:
            failures.append(f"install.ps1 sandbox extraction failed: {exc}")

        try:
            failures += check_protected_tree_static(install_text)
            pt_wd, pt_raw, pt_done = run_protected_tree_sandbox(install_text)
            failures += evaluate_protected_tree_sandbox(pt_wd, pt_raw, pt_done)
        except ExtractError as exc:
            failures.append(f"install.ps1 protected-tree sandbox extraction failed: {exc}")

    if args.stage.exists():
        failures += check_stage(args.stage)
    else:
        print(f"NOTE: stage directory {args.stage} not present; freshness check skipped")

    for msg in failures:
        print(f"FAIL: {msg}")
    if failures:
        return 1
    print("PASS: packaging contracts (build-all stage refresh + Package guard, "
          "install.ps1 preflight behavior 4 cases, stage freshness, "
          "plan + placement + legacy cleanup sandbox, New-ProtectedTree reader ACL static + inheritance sandbox)")
    return 0


def selftest() -> int:
    failures = []
    install_text = INSTALL.read_text(encoding="utf-8", errors="replace")
    build_text = BUILD_ALL.read_text(encoding="utf-8", errors="replace")

    # baseline must be clean
    base_static = check_build_all(build_text)
    base_cases, base_raw = run_preflight(install_text)
    base_preflight = evaluate_preflight(base_cases, base_raw)
    base_wd, base_sb_raw, base_done = run_sandbox(install_text)
    base_sandbox = evaluate_sandbox(base_wd, base_sb_raw, base_done)
    base_pt_static = check_protected_tree_static(install_text)
    base_pt_wd, base_pt_raw, base_pt_done = run_protected_tree_sandbox(install_text)
    base_pt = evaluate_protected_tree_sandbox(base_pt_wd, base_pt_raw, base_pt_done)
    if base_static or base_preflight or base_sandbox or base_pt_static or base_pt:
        print("FAIL: baseline does not pass:", base_static + base_preflight + base_sandbox + base_pt_static + base_pt)
        return 1
    print("PASS: baseline (build-all static + preflight behavior + sandbox install + protected-tree ACL)")

    caught = 0
    total = 0

    # mutation 1: legacy allowance removed -> legacy_with_sentinel must be rejected
    total += 1
    needle = "if ($hadSentinel) { $known += $legacyItems }"
    if install_text.count(needle) != 1:
        failures.append(f"m1 setup: needle count {install_text.count(needle)} != 1")
    else:
        mut = install_text.replace(needle, "if ($false) { $known += $legacyItems }")
        cases, raw = run_preflight(mut)
        msgs = evaluate_preflight(cases, raw)
        if msgs and cases.get("legacy_with_sentinel", "").startswith("BLOCK|"):
            print("caught m1_legacy_allowance_removed:", msgs[0])
            caught += 1
        else:
            failures.append("m1: gate did NOT catch a rejected legacy layout")

    # mutation 2: stage refresh block after -Skip pc removed
    total += 1
    try:
        _, pc_end = find_block(build_text, "if ($Skip -notcontains 'pc') {")
        r_start, r_end = find_block(build_text, "if (Test-Path $stage) {", pc_end)
        mut = build_text[:r_start] + build_text[r_end:]
        msgs = check_build_all(mut)
        if any("stage refresh block" in m for m in msgs):
            print("caught m2_stage_refresh_removed:", msgs[0])
            caught += 1
        else:
            failures.append(f"m2: gate did NOT catch a missing refresh block ({msgs})")
    except ExtractError as exc:
        failures.append(f"m2 setup: {exc}")

    # mutation 3: Package freshness guard weakened
    total += 1
    old_pair = '"$root\\pc\\installer\\install.ps1", "$stage\\install.ps1"'
    if build_text.count(old_pair) != 1:
        failures.append(f"m3 setup: needle count {build_text.count(old_pair)} != 1")
    else:
        mut = build_text.replace(old_pair, '"$root\\pc\\installer\\install.ps1", "$stage\\other.ps1"')
        msgs = check_build_all(mut)
        if any("freshness guard" in m for m in msgs):
            print("caught m3_package_guard_weakened:", msgs[0])
            caught += 1
        else:
            failures.append(f"m3: gate did NOT catch a weakened Package guard ({msgs})")

    # mutation 4: stale stage copy is detected
    total += 1
    tmp = Path(tempfile.mkdtemp(prefix="rincast-stage-mut-"))
    for src_rel, stage_name in STAGE_FILES:
        (tmp / stage_name).write_bytes((REPO / src_rel).read_bytes())
    if check_stage(tmp):
        failures.append("m4 setup: fresh temp stage reported stale")
    else:
        with (tmp / "install.ps1").open("ab") as f:
            f.write(b"\n# stale\n")
        msgs = check_stage(tmp)
        if any("install.ps1" in m and "stale" in m for m in msgs):
            print("caught m4_stale_stage:", msgs[0])
            caught += 1
        else:
            failures.append(f"m4: gate did NOT catch a stale stage ({msgs})")

    # mutation 5: the r39 bug returns - $rel taken relative to the item folder, not the package
    total += 1
    old_rel = "$rel = $f.FullName.Substring($source.Length).TrimStart('\\')"
    new_rel = "$rel = $f.FullName.Substring($from.Length).TrimStart('\\')"
    if install_text.count(old_rel) != 1:
        failures.append(f"m5 setup: needle count {install_text.count(old_rel)} != 1")
    else:
        mut = install_text.replace(old_rel, new_rel)
        try:
            wd, raw, done = run_sandbox(mut)
            msgs = evaluate_sandbox(wd, raw, done)
            if msgs:
                print("caught m5_rel_relative_to_item_folder:", msgs[0])
                caught += 1
            else:
                failures.append("m5: gate did NOT catch $rel relative to the item folder")
        except ExtractError as exc:
            failures.append(f"m5 setup: {exc}")

    # mutation 6: reader SID ALL APPLICATION PACKAGES dropped from $readerSids (static must catch)
    total += 1
    sid_line = "[System.Security.Principal.SecurityIdentifier]::new('S-1-15-2-1')"
    if install_text.count(sid_line) < 1:
        failures.append(f"m6 setup: needle count {install_text.count(sid_line)} < 1")
    else:
        mut = _drop_reader_sid_line(install_text, sid_line)
        msgs = check_protected_tree_static(mut)
        if any("S-1-15-2-1" in m for m in msgs):
            print("caught m6_reader_sid_app_packages_removed:", msgs[0])
            caught += 1
        else:
            failures.append(f"m6: gate did NOT catch a missing reader SID ({msgs})")

    # mutation 7: reader ACE weakened to FullControl (static must catch)
    total += 1
    old_rule = "$sid, [System.Security.AccessControl.FileSystemRights]::ReadAndExecute,"
    new_rule = "$sid, [System.Security.AccessControl.FileSystemRights]::FullControl,"
    if install_text.count(old_rule) < 1:
        failures.append(f"m7 setup: needle count {install_text.count(old_rule)} < 1")
    else:
        mut = install_text.replace(old_rule, new_rule)
        msgs = check_protected_tree_static(mut)
        if any("FullControl" in m or "ReadAndExecute" in m for m in msgs):
            print("caught m7_reader_ace_fullcontrol:", msgs[0])
            caught += 1
        else:
            failures.append(f"m7: gate did NOT catch a FullControl reader ACE ({msgs})")

    # mutation 8: ObjectInherit stripped from the shared inherit flags (static must catch)
    total += 1
    old_inh = ("$inherit = [System.Security.AccessControl.InheritanceFlags]::ContainerInherit "
               "-bor [System.Security.AccessControl.InheritanceFlags]::ObjectInherit")
    new_inh = "$inherit = [System.Security.AccessControl.InheritanceFlags]::ContainerInherit"
    if install_text.count(old_inh) != 1:
        failures.append(f"m8 setup: needle count {install_text.count(old_inh)} != 1")
    else:
        mut = install_text.replace(old_inh, new_inh)
        msgs = check_protected_tree_static(mut)
        if any("ObjectInherit" in m for m in msgs):
            print("caught m8_reader_ace_object_inherit_removed:", msgs[0])
            caught += 1
        else:
            failures.append(f"m8: gate did NOT catch a missing ObjectInherit flag ({msgs})")

    # mutation 9: reader SID ALL RESTRICTED APPLICATION PACKAGES dropped; static AND the
    # dynamic inheritance sandbox must both catch it (linkage check).
    total += 1
    sid_line = "[System.Security.Principal.SecurityIdentifier]::new('S-1-15-2-2')"
    if install_text.count(sid_line) < 1:
        failures.append(f"m9 setup: needle count {install_text.count(sid_line)} < 1")
    else:
        mut = _drop_reader_sid_line(install_text, sid_line)
        msgs_static = check_protected_tree_static(mut)
        try:
            wd, raw, done = run_protected_tree_sandbox(mut)
            msgs_dyn = evaluate_protected_tree_sandbox(wd, raw, done)
        except ExtractError as exc:
            failures.append(f"m9 setup: {exc}")
            msgs_dyn = []
        if (any("S-1-15-2-2" in m for m in msgs_static) and
                any("S-1-15-2-2" in m for m in msgs_dyn)):
            print("caught m9_reader_sid_restricted_packages_removed:",
                  msgs_static[0], "|", msgs_dyn[0])
            caught += 1
        else:
            failures.append("m9: gate did NOT catch a missing reader SID dynamically "
                            f"(static={msgs_static}, dynamic={msgs_dyn})")

    # mutation 10: reader ACE gets a writing right (WriteData) instead of plain RX
    # (static writer-ACE lockdown must catch it).
    total += 1
    old_rx = "$sid, [System.Security.AccessControl.FileSystemRights]::ReadAndExecute,"
    new_rx = "$sid, [System.Security.AccessControl.FileSystemRights]::WriteData,"
    if install_text.count(old_rx) < 1:
        failures.append(f"m10 setup: needle count {install_text.count(old_rx)} < 1")
    else:
        mut = install_text.replace(old_rx, new_rx)
        msgs = check_protected_tree_static(mut)
        if any("WriteData" in m and "non-admin" in m for m in msgs):
            print("caught m10_reader_ace_writing_right:", msgs[0])
            caught += 1
        else:
            failures.append(f"m10: gate did NOT catch a writing reader ACE ({msgs})")

    # mutation 11: a foreign hardcoded SID gets FullControl alongside the admin ACEs
    # (static writer-ACE lockdown must catch it; it is not $sysSid/$admSid).
    total += 1
    foreign_sid = "S-1-5-21-999999999-999999999-999999999-1001"
    anchor = "foreach ($sid in $readerSids) {"
    inject = ("$acl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new("
              "[System.Security.Principal.SecurityIdentifier]::new('" + foreign_sid + "'), "
              "[System.Security.AccessControl.FileSystemRights]::FullControl, $inherit, "
              "[System.Security.AccessControl.PropagationFlags]::None, "
              "[System.Security.AccessControl.AccessControlType]::Allow))\n        ")
    if install_text.count(anchor) != 1:
        failures.append(f"m11 setup: needle count {install_text.count(anchor)} != 1")
    else:
        mut = install_text.replace(anchor, inject + anchor)
        msgs = check_protected_tree_static(mut)
        if any(foreign_sid in m and "FullControl" in m for m in msgs):
            print("caught m11_foreign_sid_fullcontrol:", msgs[0])
            caught += 1
        else:
            failures.append(f"m11: gate did NOT catch a foreign FullControl SID ({msgs})")

    # mutation 12: Assert-NoReparseChain throw removed — the Layer4 sandbox junction
    # negative case must notice the guard going silent (P2-5 dynamic linkage).
    total += 1
    throw_line = 'throw "Refusing reparse point inside the install tree: $cur"'
    if install_text.count(throw_line) != 1:
        failures.append(f"m12 setup: needle count {install_text.count(throw_line)} != 1")
    else:
        mut = install_text.replace(throw_line, ";")
        wd = None
        try:
            wd, raw, done = run_sandbox(mut)
            msgs = evaluate_sandbox(wd, raw, done) if wd else ["m12 setup: sandbox failed to run"]
        except ExtractError as exc:
            failures.append(f"m12 setup: {exc}")
            msgs = []
        if any("JUNCTION_ASSERT_BLOCKED" in m for m in msgs):
            print("caught m12_reparse_guard_removed:", msgs[0])
            caught += 1
        else:
            failures.append(f"m12: gate did NOT catch a neutralized reparse guard ({msgs})")
        if wd:
            shutil.rmtree(wd, ignore_errors=True)

    # mutation 13: reader ACE escalated to FullControl caught by the DYNAMIC sandbox
    # alone (proves symbolic SDDL 'FA' is parsed and its write bits flagged, not skipped).
    total += 1
    if install_text.count(old_rule) < 1:
        failures.append(f"m13 setup: needle count {install_text.count(old_rule)} < 1")
    else:
        mut = install_text.replace(old_rule, new_rule)
        wd = None
        try:
            wd, raw, done = run_protected_tree_sandbox(mut)
            msgs_dyn = evaluate_protected_tree_sandbox(wd, raw, done)
        except ExtractError as exc:
            failures.append(f"m13 setup: {exc}")
            msgs_dyn = []
        finally:
            if wd:
                shutil.rmtree(wd, ignore_errors=True)
        if any("write/delete bits" in m for m in msgs_dyn):
            print("caught m13_dynamic_reader_fullcontrol_fa:", msgs_dyn[0])
            caught += 1
        else:
            failures.append("m13: dynamic sandbox did NOT catch a FullControl reader ACE (FA)")

    # mutation 14: foreign SID FullControl ACE caught by the DYNAMIC non-owner writer check.
    total += 1
    if install_text.count(anchor) != 1:
        failures.append(f"m14 setup: needle count {install_text.count(anchor)} != 1")
    else:
        mut = install_text.replace(anchor, inject + anchor)
        wd = None
        try:
            wd, raw, done = run_protected_tree_sandbox(mut)
            msgs_dyn = evaluate_protected_tree_sandbox(wd, raw, done)
        except ExtractError as exc:
            failures.append(f"m14 setup: {exc}")
            msgs_dyn = []
        finally:
            if wd:
                shutil.rmtree(wd, ignore_errors=True)
        if any(foreign_sid in m and "non-owner SID" in m for m in msgs_dyn):
            print("caught m14_dynamic_foreign_sid_writer:", msgs_dyn[0])
            caught += 1
        else:
            failures.append("m14: dynamic sandbox did NOT catch a foreign writer SID")

    # mutation 15: generic write/all bits and unparseable SDDL rights tokens rejected
    # (synthetic SDDL fed directly to the evaluator; no PowerShell spawn needed).
    total += 1
    m15_ok = True
    m15_sample = ""

    def _synth_pt_raw(reader_right_for_restricted: str) -> str:
        sddl = ("O:S-1-5-18G:S-1-5-18D:P"
                "(A;OICI;FA;;;S-1-5-18)"
                "(A;OICI;0x1200a9;;;BU)"
                "(A;OICI;0x1200a9;;;AC)"
                f"(A;OICI;{reader_right_for_restricted};;;S-1-15-2-2)")
        return "TARGET|t1\nSDDL|t1|" + sddl + "\n"

    clean_msgs = evaluate_protected_tree_sandbox(Path("."), _synth_pt_raw("0x1200a9"), True)
    if clean_msgs:
        m15_ok = False
        m15_sample = f"clean synthetic SDDL flagged: {clean_msgs}"
    for bad_right in ("GW", "GA", "0x40000000", "BOGUS_RIGHTS"):
        bad_msgs = evaluate_protected_tree_sandbox(Path("."), _synth_pt_raw(bad_right), True)
        if not bad_msgs and m15_ok:
            m15_ok = False
            m15_sample = f"bad right {bad_right} NOT flagged"
    if m15_ok:
        print("caught m15_sddl_generic_and_unparseable_rights: GW/GA/0x40000000/unparseable rejected")
        caught += 1
    else:
        failures.append("m15: SDDL rights parser hole: " + m15_sample)

    # mutation 16: non-admin writer ACE outside New-ProtectedTree (in Write-InstallServiceState)
    # caught by the file-wide static writer scan.
    total += 1
    state_anchor = ("$dirAcl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new("
                    "$admSid,")
    if install_text.count(state_anchor) != 1:
        failures.append(f"m16 setup: needle count {install_text.count(state_anchor)} != 1")
    else:
        inject_state = ("$dirAcl.AddAccessRule([System.Security.AccessControl.FileSystemAccessRule]::new("
                        "[System.Security.Principal.SecurityIdentifier]::new('" + foreign_sid + "'), "
                        "[System.Security.AccessControl.FileSystemRights]::WriteData, $dirInherit, "
                        "[System.Security.AccessControl.PropagationFlags]::None, "
                        "[System.Security.AccessControl.AccessControlType]::Allow))\n        ")
        mut = install_text.replace(state_anchor, inject_state + state_anchor)
        msgs = check_protected_tree_static(mut)
        if any(m.startswith("install.ps1:") and "WriteData" in m for m in msgs):
            print("caught m16_writer_ace_outside_protected_tree:", msgs[0])
            caught += 1
        else:
            failures.append("m16: file-wide writer scan did NOT catch a writer ACE outside "
                            f"New-ProtectedTree ({msgs})")

    print(f"\nselftest: {caught}/{total} mutations caught")
    for f in failures:
        print("FAIL:", f)
    return 0 if (caught == total and not failures) else 1


if __name__ == "__main__":
    sys.exit(main())
