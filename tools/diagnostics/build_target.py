#!/usr/bin/env python3
"""Build a single CMake target in the unified build/pc tree.

Read-only helper (it only builds into the existing build tree; not part of the gates).
Usage: python tools/diagnostics/build_target.py [target]
Default target: rincast-core-tests.

R11 E11-02: this used to import glm-toolkit/make_packages.py, which does not exist, and
the legacy tools/diagnostics/make_packages.py copy targets the old nested RinCast/ layout
anyway. The three values it borrowed are defined here against this repository's tree.
"""
import os
import shutil
import subprocess
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parents[2]
BUILD = REPO / "build" / "pc"
CMAKE = shutil.which("cmake") or r"C:\Program Files\CMake\bin\cmake.exe"

# MSB6001 workaround: a duplicated '}' variable in this session's environment breaks MSBuild.
CLEAN_ENV = {
    "SYSTEMROOT": r"C:\WINDOWS", "WINDIR": r"C:\WINDOWS", "SystemDrive": "C:",
    "COMSPEC": r"C:\WINDOWS\system32\cmd.exe",
    "TEMP": os.environ.get("TEMP", ""), "TMP": os.environ.get("TMP", ""),
    "USERPROFILE": os.environ.get("USERPROFILE", ""), "HOMEDRIVE": os.environ.get("HOMEDRIVE", ""), "HOMEPATH": os.environ.get("HOMEPATH", ""),
    "PATHEXT": ".COM;.EXE;.BAT;.CMD",
    "PATH": r"C:\WINDOWS\system32;C:\WINDOWS;C:\WINDOWS\System32\Wbem;C:\Program Files\CMake\bin",
}

if not (BUILD / "CMakeCache.txt").is_file():
    print(f"ERROR: no configured build tree at {BUILD} (configure pc/ first).", file=sys.stderr)
    sys.exit(1)

target = sys.argv[1] if len(sys.argv) > 1 else "rincast-core-tests"
cmd = [CMAKE, "--build", str(BUILD), "--config", "Release", "--target", target,
       "--parallel", "--", "/nodeReuse:false"]
p = subprocess.run(cmd, env=CLEAN_ENV, capture_output=True, text=True,
                   encoding="utf-8", errors="replace")
sys.stdout.write(p.stdout[-6000:])
sys.stderr.write(p.stderr[-3000:])
print(f"\nBUILD_TARGET={target} EXIT={p.returncode}")
sys.exit(p.returncode)