#!/usr/bin/env python3
"""Behavior-level offline gate for the installer native-move runtime contracts.

The install.ps1 Win32 placement layer was once green under static checks but failed
on a real install with win32=203. The root causes are Windows PowerShell 5.1 runtime
semantics:

  * ``$null`` bound to a C# ``[string]`` parameter becomes ``""``, so
    ``ReplaceFileW("")`` fails with ERROR_PATH_NOT_FOUND (3) instead of meaning
    "no backup file";
  * ``Marshal.GetLastWin32Error()`` read from PowerShell after the P/Invoke returns
    a clobbered 203 instead of the real busy code (5/32/33);
  * after the locked target is moved aside, the retry must take the MoveFileExW
    path (``$false``), not ReplaceFileW on a missing target.

This gate never runs install.ps1 as a whole. It extracts the following pieces
straight from ``pc/installer/install.ps1`` (nothing is copied by hand) and loads
them into a real Windows PowerShell 5.1 child process:

  1. the ``if (-not ('RinCastSetup.NativeMove' ...))`` Add-Type wrapper block;
  2. the placement constants (``$REPLACEFILE_NONE`` ... ``$script:busyErrorCodes``);
  3. ``function ConvertTo-ExtendedPath``;
  4. ``function Place-Stage``;
  5. the third argument of the move-aside retry ``Place-Stage`` call site.

Seven scenarios run against a throwaway temp tree on the real filesystem:

  1. existing, unlocked target  -> replace succeeds, content swapped, stage gone;
  2a. FileShare.ReadWrite lock  -> Place-Stage returns 0 or a busy code, no throw;
  2b. target renamed aside, retry with the source-extracted WasExisting flag
     -> replace succeeds, content swapped;
  3.  FileShare.None exclusive lock -> busy code {5,32,33}, never 0/3/203, no throw;
  4.  brand-new target -> MoveFileExW path succeeds, content equals stage content;
  5.  direct ReplaceFileW with ``$null`` backup -> returns 0, result is an int;
  6.  MoveFileExW DELAY_UNTIL_REBOOT -> no throw, integer result (0 or 5);
  7.  ``\\?\`` extended path placement, idempotency and empty-input handling.

``--selftest`` copies install.ps1 to a temp file, applies three negative mutations
(``$null`` parameter typed back to ``[string]``, clobbered error code 203, retry
flag back to ``$true``), and verifies each one is caught at runtime.
"""
from pathlib import Path
import argparse
import os
import re
import subprocess
import sys
import tempfile

REPO = Path(__file__).resolve().parent.parent
DEFAULT_INSTALL = REPO / "pc/installer/install.ps1"
POWERSHELL = r"C:\Windows\System32\WindowsPowerShell\v1.0\powershell.exe"
SCENARIO_TIMEOUT = 120
BUSY_CODES = {5, 32, 33}

WRAPPER_MARKER = "if (-not ('RinCastSetup.NativeMove' -as [type]))"
CONST_FIRST = "$REPLACEFILE_NONE = 0"
CONST_LAST = "$script:busyErrorCodes = @(5, 32, 33)"
RETRY_CALL_RE = re.compile(r"Place-Stage\s+\$entry\.Stage\s+\$target\s+(\$true|\$false)\b")


# ---------------------------------------------------------------------------
# Source extraction
# ---------------------------------------------------------------------------

class ExtractError(Exception):
    """Raised when a required source fragment cannot be located."""


def _brace_balanced_end(text: str, open_brace: int) -> int:
    """Return index just past the closing ``}`` matching the ``{`` at ``open_brace``.

    The scan is PowerShell-aware: single/double quoted strings, line and block
    comments, and ``@' ... '@`` / ``@" ... "@`` here-strings are skipped so braces
    inside them do not count.
    """
    depth = 0
    state = "code"  # code | sq | dq | linecomment | blockcomment | here_sq | here_dq
    line_start = True
    i = open_brace
    n = len(text)
    while i < n:
        ch = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if state == "code":
            if line_start and ch == "#" and nxt == ">":
                state = "blockcomment"
                i += 2
                line_start = False
                continue
            if ch == "#":
                state = "linecomment"
            elif ch == "'":
                state = "sq"
            elif ch == '"':
                state = "dq"
            elif ch == "@" and nxt == "'":
                state = "here_sq"
                i += 2
                line_start = False
                continue
            elif ch == "@" and nxt == '"':
                state = "here_dq"
                i += 2
                line_start = False
                continue
            elif ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    return i + 1
        elif state == "sq":
            if ch == "'":
                if nxt == "'":
                    i += 2
                    continue
                state = "code"
        elif state == "dq":
            if ch == "`":
                i += 2
                continue
            if ch == '"':
                state = "code"
        elif state == "linecomment":
            if ch == "\n":
                state = "code"
        elif state == "blockcomment":
            if ch == "#" and nxt == ">":
                state = "code"
                i += 2
                continue
        elif state == "here_sq":
            if line_start and ch == "'" and nxt == "@":
                state = "code"
                i += 2
                line_start = False
                continue
        elif state == "here_dq":
            if line_start and ch == '"' and nxt == "@":
                state = "code"
                i += 2
                line_start = False
                continue
        if ch == "\n":
            line_start = True
        else:
            line_start = False
        i += 1
    return -1


def extract_wrapper_block(src: str) -> str:
    start = src.find(WRAPPER_MARKER)
    if start < 0:
        raise ExtractError("NativeMove wrapper if-block marker not found")
    open_brace = src.find("{", start)
    if open_brace < 0:
        raise ExtractError("NativeMove wrapper opening brace not found")
    end = _brace_balanced_end(src, open_brace)
    if end < 0:
        raise ExtractError("NativeMove wrapper block braces did not balance")
    return src[start:end].rstrip() + "\n"


def extract_constants(src: str) -> str:
    first = src.find(CONST_FIRST)
    if first < 0:
        raise ExtractError("constant $REPLACEFILE_NONE = 0 not found")
    last = src.find(CONST_LAST, first)
    if last < 0:
        raise ExtractError("constant $script:busyErrorCodes not found")
    line_end = src.find("\n", last)
    if line_end < 0:
        line_end = last
    return src[first:line_end].rstrip() + "\n"


def extract_function(src: str, name: str) -> str:
    marker = f"function {name}"
    start = src.find(marker)
    if start < 0:
        raise ExtractError(f"function {name} not found")
    open_brace = src.find("{", start)
    if open_brace < 0:
        raise ExtractError(f"function {name} opening brace not found")
    end = _brace_balanced_end(src, open_brace)
    if end < 0:
        raise ExtractError(f"function {name} braces did not balance")
    return src[start:end].rstrip() + "\n"


def extract_retry_arg(src: str) -> str:
    match = RETRY_CALL_RE.search(src)
    if not match:
        raise ExtractError("move-aside retry Place-Stage call site not found")
    return match.group(1)


# ---------------------------------------------------------------------------
# PowerShell driver generation
# ---------------------------------------------------------------------------

DRIVER_TEMPLATE = r"""$ErrorActionPreference = 'Stop'
$root = $env:TEST_ROOT
if (-not $root) { $root = $PWD.Path }

# --- extracted from install.ps1: NativeMove wrapper ---
@@WRAPPER@@

# --- extracted: placement constants ---
@@CONSTANTS@@

# --- extracted: ConvertTo-ExtendedPath ---
@@CONVERT@@

# --- extracted: Place-Stage ---
@@PLACESTAGE@@

if ('RinCastSetup.NativeMove' -as [type]) { Write-Output 'TYPE_PRESENT=yes' } else { Write-Output 'TYPE_PRESENT=no' }

function Write-TestFile([string]$Path, [string]$Content) {
    [System.IO.File]::WriteAllText($Path, $Content)
}

function Flatten-Message($Exception) {
    return ($Exception.Exception.Message -replace '\s+', ' ')
}

# ---- SCENARIO 1: existing unlocked target is replaced atomically ----
try {
    $s1 = Join-Path $root 's1.stage'
    $t1 = Join-Path $root 's1.target'
    Write-TestFile $s1 'stage-content-v1'
    Write-TestFile $t1 'old-content'
    $rc1 = Place-Stage $s1 $t1 $true
    $c1 = [System.IO.File]::ReadAllText($t1)
    $ok1 = ($c1 -eq 'stage-content-v1')
    $gone1 = -not (Test-Path -LiteralPath $s1)
    Write-Output ("SCENARIO 1 RESULT={0} CONTENT_MATCH={1} STAGE_GONE={2}" -f $rc1, $(if($ok1){'yes'}else{'no'}), $(if($gone1){'yes'}else{'no'}))
} catch {
    Write-Output ("SCENARIO 1 EXCEPTION={0}" -f (Flatten-Message $_))
}

# ---- SCENARIO 2a: FileShare.ReadWrite lock; 2b: target moved aside, retry with source flag ----
try {
    $s2 = Join-Path $root 's2.stage'
    $t2 = Join-Path $root 's2.target'
    Write-TestFile $s2 'stage-content-v2'
    Write-TestFile $t2 'old-content-2'
    $fs2 = [System.IO.File]::Open($t2, 'Open', 'ReadWrite', 'ReadWrite')
    $rc2a = $null
    try {
        $rc2a = Place-Stage $s2 $t2 $true
    } catch {
        $rc2a = 'EXC:' + (Flatten-Message $_)
    }
    Write-Output ("SCENARIO 2a RESULT={0}" -f $rc2a)
    $fs2.Close(); $fs2.Dispose()
    $aside = $t2 + '.old'
    Move-Item -LiteralPath $t2 -Destination $aside -Force
    $rc2b = $null
    $ok2b = $false
    try {
        $rc2b = Place-Stage $s2 $t2 @@RETRY_ARG@@
        $c2 = [System.IO.File]::ReadAllText($t2)
        $ok2b = ($c2 -eq 'stage-content-v2')
    } catch {
        $rc2b = 'EXC:' + (Flatten-Message $_)
    }
    Write-Output ("SCENARIO 2b RESULT={0} CONTENT_MATCH={1} RETRY_ARG=@@RETRY_ARG@@" -f $rc2b, $(if($ok2b){'yes'}else{'no'}))
} catch {
    Write-Output ("SCENARIO 2 EXCEPTION={0}" -f (Flatten-Message $_))
}

# ---- SCENARIO 3: FileShare.None exclusive lock -> busy code, no throw, no clobbered code ----
try {
    $s3 = Join-Path $root 's3.stage'
    $t3 = Join-Path $root 's3.target'
    Write-TestFile $s3 'stage-content-v3'
    Write-TestFile $t3 'old-content-3'
    $fs3 = [System.IO.File]::Open($t3, 'Open', 'ReadWrite', 'None')
    $rc3 = $null
    try {
        $rc3 = Place-Stage $s3 $t3 $true
    } catch {
        $rc3 = 'EXC:' + (Flatten-Message $_)
    }
    Write-Output ("SCENARIO 3 RESULT={0}" -f $rc3)
    $fs3.Close(); $fs3.Dispose()
} catch {
    Write-Output ("SCENARIO 3 EXCEPTION={0}" -f (Flatten-Message $_))
}

# ---- SCENARIO 4: brand-new target takes the MoveFileExW path ----
try {
    $s4 = Join-Path $root 's4.stage'
    $t4 = Join-Path $root 's4.target'
    Write-TestFile $s4 'stage-content-v4'
    $rc4 = Place-Stage $s4 $t4 $false
    $c4 = [System.IO.File]::ReadAllText($t4)
    $ok4 = ($c4 -eq 'stage-content-v4')
    Write-Output ("SCENARIO 4 RESULT={0} CONTENT_MATCH={1}" -f $rc4, $(if($ok4){'yes'}else{'no'}))
} catch {
    Write-Output ("SCENARIO 4 EXCEPTION={0}" -f (Flatten-Message $_))
}

# ---- SCENARIO 5: direct ReplaceFileW with $null backup; $null must stay null ----
try {
    $s5 = Join-Path $root 's5.stage'
    $t5 = Join-Path $root 's5.target'
    Write-TestFile $s5 'stage-content-v5'
    Write-TestFile $t5 'old-content-5'
    $lpT5 = ConvertTo-ExtendedPath $t5
    $lpS5 = ConvertTo-ExtendedPath $s5
    $v5 = [RinCastSetup.NativeMove]::ReplaceFileW($lpT5, $lpS5, $null, $REPLACEFILE_NONE, [IntPtr]::Zero, [IntPtr]::Zero)
    $c5 = [System.IO.File]::ReadAllText($t5)
    $ok5 = ($c5 -eq 'stage-content-v5')
    $type5 = $v5.GetType().Name
    Write-Output ("SCENARIO 5 RESULT={0} TYPE={1} CONTENT_MATCH={2}" -f $v5, $type5, $(if($ok5){'yes'}else{'no'}))
} catch {
    Write-Output ("SCENARIO 5 EXCEPTION={0}" -f (Flatten-Message $_))
}

# ---- SCENARIO 6: MoveFileExW DELAY_UNTIL_REBOOT; integer result, no throw ----
try {
    $s6 = Join-Path $root 's6.reboot'
    Write-TestFile $s6 'reboot-me'
    $lp6 = ConvertTo-ExtendedPath $s6
    $v6 = $null
    try {
        $v6 = [RinCastSetup.NativeMove]::MoveFileExW($lp6, $null, $MOVEFILE_DELAY_UNTIL_REBOOT)
    } catch {
        $v6 = 'EXC:' + (Flatten-Message $_)
    }
    if ($v6 -is [int]) { $type6 = 'Int32' }
    elseif ($v6 -is [long]) { $type6 = 'Int64' }
    else { $type6 = 'Other' }
    Write-Output ("SCENARIO 6 RESULT={0} TYPE={1}" -f $v6, $type6)
} catch {
    Write-Output ("SCENARIO 6 EXCEPTION={0}" -f (Flatten-Message $_))
}

# Best-effort: drop our own pending-file entries from the reboot registry value.
# Non-admin runs could not register anything (result 5); cleanup failure is never a gate failure.
try {
    $regKey = 'HKLM:\SYSTEM\CurrentControlSet\Control\Session Manager'
    $pending = (Get-ItemProperty -LiteralPath $regKey -Name PendingFileRenameOperations -ErrorAction SilentlyContinue).PendingFileRenameOperations
    if ($pending) {
        $rootEx = ConvertTo-ExtendedPath $root
        $kept = @()
        foreach ($entry in $pending) {
            if ($entry -and ($entry.StartsWith($root) -or $entry.StartsWith($rootEx))) { continue }
            $kept += $entry
        }
        try {
            Set-ItemProperty -LiteralPath $regKey -Name PendingFileRenameOperations -Value $kept -ErrorAction Stop
            Write-Output 'REG_CLEANUP=ok'
        } catch {
            Write-Output 'REG_CLEANUP=skipped'
        }
    } else {
        Write-Output 'REG_CLEANUP=none'
    }
} catch {
    Write-Output 'REG_CLEANUP=skipped'
}

# ---- SCENARIO 7: extended \\?\ path placement, idempotency, empty input ----
try {
    $s7 = Join-Path $root 's7.stage'
    $t7 = Join-Path $root 's7.target'
    Write-TestFile $s7 'stage-content-v7'
    Write-TestFile $t7 'old-content-7'
    $ex7 = ConvertTo-ExtendedPath $t7
    $idem7 = ((ConvertTo-ExtendedPath $ex7) -eq $ex7)
    $empty7 = ((ConvertTo-ExtendedPath '') -eq '')
    $extended7 = $ex7.StartsWith('\\?\')
    $rc7 = Place-Stage $s7 $t7 $true
    $c7 = [System.IO.File]::ReadAllText($t7)
    $ok7 = ($c7 -eq 'stage-content-v7')
    Write-Output ("SCENARIO 7 RESULT={0} CONTENT_MATCH={1} EXTENDED={2} IDEMPOTENT={3} EMPTY={4}" -f $rc7, $(if($ok7){'yes'}else{'no'}), $(if($extended7){'yes'}else{'no'}), $(if($idem7){'yes'}else{'no'}), $(if($empty7){'yes'}else{'no'}))
} catch {
    Write-Output ("SCENARIO 7 EXCEPTION={0}" -f (Flatten-Message $_))
}
"""


def build_driver(src: str) -> tuple[str, str]:
    """Extract fragments from source text; return (driver_text, retry_arg)."""
    wrapper = extract_wrapper_block(src)
    constants = extract_constants(src)
    convert = extract_function(src, "ConvertTo-ExtendedPath")
    placestage = extract_function(src, "Place-Stage")
    retry_arg = extract_retry_arg(src)
    driver = (DRIVER_TEMPLATE
              .replace("@@WRAPPER@@", wrapper)
              .replace("@@CONSTANTS@@", constants)
              .replace("@@CONVERT@@", convert)
              .replace("@@PLACESTAGE@@", placestage)
              .replace("@@RETRY_ARG@@", retry_arg))
    return driver, retry_arg


# ---------------------------------------------------------------------------
# Report evaluation
# ---------------------------------------------------------------------------

def parse_report(text: str) -> dict:
    report: dict = {}
    for line in text.splitlines():
        line = line.strip()
        m = re.match(r"SCENARIO\s+(\S+)\s+(.*)", line)
        if not m:
            continue
        sid, rest = m.group(1), m.group(2)
        kv = dict(re.findall(r"(\w+)=(\S+)", rest))
        report.setdefault(sid, {}).update(kv)
    return report


def _is_busy(value: str) -> bool:
    return value in {str(c) for c in BUSY_CODES}


def evaluate(report: dict, retry_arg: str) -> list[str]:
    """Return list of failure messages; empty list means all scenarios passed."""
    failures: list[str] = []

    def check(sid: str, ok: bool, detail: str) -> None:
        if not ok:
            failures.append(f"scenario {sid}: {detail} (got {report.get(sid, {})})")

    s1 = report.get("1", {})
    check("1", s1.get("RESULT") == "0" and s1.get("CONTENT_MATCH") == "yes",
          "expected RESULT=0 with swapped content")

    s2a = report.get("2a", {})
    res2a = s2a.get("RESULT", "")
    check("2a", res2a == "0" or _is_busy(res2a),
          "expected RESULT=0 or a busy code {5,32,33}, no exception")

    s2b = report.get("2b", {})
    check("2b", s2b.get("RESULT") == "0" and s2b.get("CONTENT_MATCH") == "yes",
          "retry after move-aside must succeed with swapped content")
    if retry_arg != "$false":
        failures.append(f"retry call site third argument is {retry_arg}, expected $false")

    s3 = report.get("3", {})
    res3 = s3.get("RESULT", "")
    check("3", _is_busy(res3),
          "exclusive lock must yield a busy code {5,32,33}; never 0, 3, 203 or an exception")

    s4 = report.get("4", {})
    check("4", s4.get("RESULT") == "0" and s4.get("CONTENT_MATCH") == "yes",
          "new-target MoveFileExW path must succeed with stage content")

    s5 = report.get("5", {})
    check("5", s5.get("RESULT") == "0" and s5.get("TYPE") in ("Int32", "Int64")
          and s5.get("CONTENT_MATCH") == "yes",
          "direct ReplaceFileW with $null backup must return 0 as an int")

    s6 = report.get("6", {})
    check("6", s6.get("RESULT") in ("0", "5") and s6.get("TYPE") in ("Int32", "Int64"),
          "DELAY_UNTIL_REBOOT call must not throw and must return an integer (0 or 5)")

    s7 = report.get("7", {})
    check("7", s7.get("RESULT") == "0" and s7.get("CONTENT_MATCH") == "yes"
          and s7.get("EXTENDED") == "yes" and s7.get("IDEMPOTENT") == "yes"
          and s7.get("EMPTY") == "yes",
          "extended-path placement, idempotency and empty input must hold")

    return failures


def evaluate_report(full_text: str, retry_arg: str) -> tuple[bool, list[str]]:
    report = parse_report(full_text)
    type_present = "TYPE_PRESENT=yes" in full_text
    failures = evaluate(report, retry_arg)
    if not type_present:
        failures.append("NativeMove type failed to load (wrapper Add-Type did not compile)")
    required = ["1", "2a", "2b", "3", "4", "5", "6", "7"]
    for sid in required:
        if sid not in report:
            failures.append(f"scenario {sid} produced no result line")
    return (not failures), failures


# ---------------------------------------------------------------------------
# Contract run
# ---------------------------------------------------------------------------

def run_contracts(source: Path) -> tuple[bool, list[str], str]:
    """Run extraction + PS5.1 scenarios against the source file.

    Returns (ok, messages, raw_ps_output).
    """
    messages: list[str] = []
    if not source.exists():
        return False, [f"source file not found: {source}"], ""
    src = source.read_text(encoding="utf-8", errors="replace")
    try:
        driver, retry_arg = build_driver(src)
    except ExtractError as exc:
        return False, [f"source extraction failed: {exc}"], ""

    workdir = Path(tempfile.mkdtemp(prefix="rincast-gate-"))
    ps1 = workdir / "driver.ps1"
    ps1.write_bytes(driver.encode("utf-8"))

    env = dict(os.environ, TEST_ROOT=str(workdir))
    try:
        proc = subprocess.run(
            [POWERSHELL, "-NoProfile", "-ExecutionPolicy", "Bypass", "-File", str(ps1)],
            capture_output=True, timeout=SCENARIO_TIMEOUT, env=env,
        )
    except subprocess.TimeoutExpired:
        return False, [f"PowerShell child timed out after {SCENARIO_TIMEOUT}s"], ""
    except OSError as exc:
        return False, [f"could not launch PowerShell: {exc}"], ""

    stdout = proc.stdout.decode("utf-8", errors="replace")
    stderr = proc.stderr.decode("utf-8", errors="replace")
    raw = stdout + "\n" + stderr
    ok, failures = evaluate_report(raw, retry_arg)
    if proc.returncode != 0 and ok:
        ok = False
        failures.append(f"PowerShell exited with code {proc.returncode}")
    if failures:
        messages.extend(failures)
    return ok, messages, raw


# ---------------------------------------------------------------------------
# Negative mutations (--selftest)
# ---------------------------------------------------------------------------

MUTATIONS = [
    {
        "name": "m1_null_backup_typed_as_string",
        "kind": "runtime-semantic",
        "transforms": [
            ("object lpBackupFileName", "string lpBackupFileName", 1),
            ("lpBackupFileName as string", "lpBackupFileName", 1),
        ],
    },
    {
        "name": "m2_clobbered_error_code_203",
        "kind": "runtime-semantic",
        "transforms": [
            ("? 0 : System.Runtime.InteropServices.Marshal.GetLastWin32Error()",
             "? 0 : 203", 2),
        ],
    },
    {
        "name": "m3_retry_flag_back_to_true",
        "kind": "runtime-semantic",
        "transforms": [
            ("Place-Stage $entry.Stage $target $false",
             "Place-Stage $entry.Stage $target $true", 1),
        ],
    },
]


def apply_mutation(src: str, transforms: list[tuple[str, str, int]]) -> str:
    out = src
    for old, new, expected in transforms:
        count = out.count(old)
        if count != expected:
            raise ExtractError(f"mutation needle count {count} != {expected} for {old!r}")
        out = out.replace(old, new)
    return out


def selftest() -> int:
    print("selftest: baseline run against the real install.ps1")
    base_ok, base_msgs, _ = run_contracts(DEFAULT_INSTALL)
    if not base_ok:
        print("FAIL: baseline source does not pass the contract gates:")
        for m in base_msgs:
            print(f"  - {m}")
        return 1
    print("PASS: baseline source passes all scenarios")

    src = DEFAULT_INSTALL.read_text(encoding="utf-8", errors="replace")
    temp_dir = Path(tempfile.mkdtemp(prefix="rincast-selftest-"))
    caught = 0
    failed = 0

    for mut in MUTATIONS:
        try:
            mutated = apply_mutation(src, mut["transforms"])
        except ExtractError as exc:
            print(f"FAIL: mutation {mut['name']} setup error: {exc}")
            failed += 1
            continue
        mut_file = temp_dir / f"{mut['name']}.ps1"
        mut_file.write_bytes(mutated.encode("utf-8"))

        ok, msgs, raw = run_contracts(mut_file)
        type_present = "TYPE_PRESENT=yes" in raw
        if ok:
            print(f"FAIL: mutation {mut['name']} was NOT caught (gate passed)")
            failed += 1
            continue
        kind = "compile-error" if not type_present else "runtime-semantic"
        if kind != mut["kind"]:
            print(f"FAIL: mutation {mut['name']} caught as {kind}, expected {mut['kind']}")
            failed += 1
            continue
        print(f"caught: {mut['name']} ({kind}): {msgs[0] if msgs else 'gate failed'}")
        caught += 1

    print(f"\nselftest: {caught}/{len(MUTATIONS)} mutations caught at runtime")
    if failed:
        return 1
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    parser.add_argument("--source", type=Path, default=None,
                        help="install.ps1 source to extract from (default: repo install.ps1)")
    parser.add_argument("--selftest", action="store_true",
                        help="run negative-mutation self test")
    args = parser.parse_args()

    if args.selftest:
        return selftest()

    source = args.source or DEFAULT_INSTALL
    ok, messages, _ = run_contracts(source)
    for msg in messages:
        print(f"FAIL: {msg}")
    if ok:
        print("PASS: installer runtime contracts (7 scenarios) enforced on real PS5.1 runtime")
        return 0
    return 1


if __name__ == "__main__":
    sys.exit(main())
