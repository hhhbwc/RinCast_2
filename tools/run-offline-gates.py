#!/usr/bin/env python3
"""One-shot offline gate orchestrator for RinCast.

Runs every offline check (C++ test binaries, Python/Node contract gates, WebUI
checks, Android build + APK integrity) from a single command, prints a uniform
table (seconds, PASS/FAIL/SKIP) and writes a JSON summary. Never launches the
product EXE and never touches a device.

  python tools/run-offline-gates.py --fast   # contracts + PC tests (~1-2 min)
  python tools/run-offline-gates.py --full   # + Android build, APK integrity, WebUI browser

SKIP contract: a gate is recorded as SKIP only when the child process exits 2
AND its stdout/stderr contains a line whose stripped form starts with ``SKIP:``
(case-sensitive). Any other exit 2 (argparse usage error, uncaught crash, tool
failure) is recorded as FAIL so a real failure can no longer be masked as a
skip.
"""
import argparse
import importlib.util
import json
import os
import signal
import subprocess
import sys
from concurrent.futures import ThreadPoolExecutor
import threading
import time
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
BUILD = REPO / "build/pc"
BIN = BUILD / "bin/Release"
OUT = REPO / "build/gate-out"
JAVA_HOME = os.environ.get("JAVA_HOME", r"C:/Program Files/Eclipse Adoptium/jdk-17.0.20.8-hotspot")
ANDROID_HOME = os.environ.get("ANDROID_HOME", r"C:/Android/Sdk")

# Python modules that the py: gates import and that must be importable by the
# interpreter used to launch them (sys.executable). Kept here so the dependency
# preflight can be reviewed and tested as a plain list.
REQUIRED_PY_MODULES = ["numpy", "yaml"]

PY_GATES = [
    "test-bounds-sync",
    "test-setting-sync",
    "test-pc-video-settings",
    "test-pc-runtime-contracts",
    "audit_mutations",
    "test-offline-suite-contracts",
    "test-diagnostic-logging-contracts",
    "test-decoder-contracts",
    "test-headset-layer-contracts",
    "test-generation-contracts",
    "test-i18n-integrity",
    "test-assetbaker-charset",
    "test-thumbstick-contracts",
    "test-installer-firewall-contracts",
    "test-headset-xr-p3-contracts",
    "test-osc-multi-sources",
    "test-shader-coordinate-pixels",
    "test-image-effect-contracts",
    "triage",
    "export-diagnostics",
    "logpair",
    "test-installer-runtime-contracts",
    "test-packaging-contracts",
    "test-offline-runner-contracts",
    "test-gate-registry-contracts",
]
# Per-gate extra args; gates not listed run bare. "--out" writes its report into gate-out/.
GATE_ARGS = {
    "test-bounds-sync": ["--out"],
    "test-setting-sync": ["--out"],
    "test-generation-contracts": ["--self-test"],
    "test-shader-coordinate-pixels": ["--selftest", "--out"],
    "test-image-effect-contracts": ["--selftest", "--out"],
    "triage": ["--selftest"],
    "export-diagnostics": ["--selftest"],
    "logpair": ["--selftest"],
}
NODE_CHECKS = ["app.js", "i18n.js"]
PC_EXES = ["rincast-streamer-tests", "rincast-core-tests", "rincast-headset-tests",
           "vr-motion-test", "json-field-test", "hello-trust-test", "portmap-test",
           "rincast-input-ipc-test"]

# Exit code for runner-owned configuration / preflight / filter errors. Deliberately
# not 2, which the runner reserves for child SKIP signalling.
EXIT_CONFIG = 3


def _has_skip_marker(stdout, stderr):
    """True if stdout or stderr has a stripped line starting with ``SKIP:``."""
    for stream in (stdout or "", stderr or ""):
        for line in stream.splitlines():
            if line.strip().startswith("SKIP:"):
                return True
    return False


def _execute_item(name, cmd, cwd, log_dir, timeout=1200, advisory=False, env=None):
    start = time.time()
    log_path = log_dir / f"{name.replace(':', '_')}.log"
    try:
        proc = subprocess.Popen(cmd, cwd=cwd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                                encoding="utf-8", errors="replace", env=env, start_new_session=True)
        try:
            stdout, stderr = proc.communicate(timeout=timeout)
            returncode = proc.returncode
        except subprocess.TimeoutExpired:
            termination = "process tree terminated"
            try:
                if os.name == "nt":
                    taskkill = str(Path(os.environ.get("SystemRoot", r"C:\Windows")) / "System32/taskkill.exe")
                    killed = subprocess.run(
                        [taskkill, "/PID", str(proc.pid), "/T", "/F"], capture_output=True,
                        encoding="utf-8", errors="replace", timeout=30)
                    if killed.returncode:
                        termination = "taskkill failed: " + (
                            killed.stderr.strip() or killed.stdout.strip() or f"exit {killed.returncode}")
                        proc.kill()
                else:
                    try:
                        os.killpg(proc.pid, signal.SIGKILL)
                    except ProcessLookupError:
                        proc.kill()
            except (OSError, subprocess.SubprocessError) as exc:
                termination = f"termination error: {exc}"
                proc.kill()
            try:
                proc.communicate(timeout=10)
            except subprocess.TimeoutExpired:
                termination += "; pipe drain timed out"
                for stream in (proc.stdout, proc.stderr):
                    if stream:
                        threading.Thread(target=stream.close, daemon=True).start()
                proc.kill()
                try:
                    proc.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    pass
            log_path.write_text(
                f"cmd: {' '.join(str(c) for c in cmd)}\nexit: TIMEOUT ({termination})\n",
                encoding="utf-8", errors="replace")
            return False, {"name": name, "status": "FAIL", "seconds": round(time.time() - start, 1),
                           "log": f"TIMEOUT ({termination})"}
        skip_marker = _has_skip_marker(stdout, stderr)
        if returncode == 2 and skip_marker:
            log_path.write_text(f"cmd: {' '.join(str(c) for c in cmd)}\nexit: {returncode} (SKIP)\n\n"
                                f"{stdout}\n{stderr}", encoding="utf-8", errors="replace")
            return True, {"name": name, "status": "SKIP", "seconds": round(time.time() - start, 1),
                          "log": str(log_path)}
        if returncode == 2:
            # Exit 2 without an explicit SKIP: marker: argparse usage error, crash or
            # tool failure. Must not be demoted to SKIP; record as FAIL.
            log_path.write_text(
                f"cmd: {' '.join(str(c) for c in cmd)}\nexit: {returncode} "
                f"(no SKIP: marker; treated as FAIL)\n\n{stdout}\n{stderr}",
                encoding="utf-8", errors="replace")
            return False, {"name": name, "status": "FAIL", "seconds": round(time.time() - start, 1),
                           "log": str(log_path)}
        ok = returncode == 0
        status = "PASS" if ok else ("WARN" if advisory else "FAIL")
        log_path.write_text(f"cmd: {' '.join(str(c) for c in cmd)}\nexit: {returncode}\n\n"
                            f"{stdout}\n{stderr}", encoding="utf-8", errors="replace")
        return ok, {"name": name, "status": status,
                    "seconds": round(time.time() - start, 1), "log": str(log_path)}
    except FileNotFoundError as e:
        return True, {"name": name, "status": "SKIP", "seconds": 0,
                      "log": f"not available: {e}"}


def run_item(name, cmd, cwd, results, log_dir, timeout=1200, advisory=False, env=None):
    ok, entry = _execute_item(name, cmd, cwd, log_dir, timeout=timeout, advisory=advisory, env=env)
    results.append(entry)
    return ok


def _validate_config(py_gates, gate_args):
    """Validate PY_GATES / GATE_ARGS consistency. Raises ValueError on problems."""
    seen = set()
    duplicates = []
    for gate in py_gates:
        if gate in seen:
            duplicates.append(gate)
        seen.add(gate)
    if duplicates:
        raise ValueError("duplicate PY_GATES entries: " + ", ".join(sorted(set(duplicates))))
    unknown_args = [key for key in gate_args if key not in seen]
    if unknown_args:
        raise ValueError("GATE_ARGS keys not present in PY_GATES: " + ", ".join(unknown_args))


def _gate_command(gate, gate_args, out_dir):
    """Build the py: gate command line; ``--out`` only affects this gate's json path."""
    cmd = [sys.executable, "-I", f"tools/{gate}.py"]
    for flag in gate_args.get(gate, []):
        if flag == "--out":
            cmd += ["--out", str(out_dir / f"{gate}.json")]
        else:
            cmd += [flag]
    return cmd


def _parse_filter_tokens(values):
    """Split comma-separated --only/--skip values. Returns (tokens, empty_parts)."""
    tokens = set()
    empties = []
    for raw in values or []:
        for part in raw.split(","):
            item = part.strip()
            if item:
                tokens.add(item)
            else:
                empties.append(part)
    return tokens, empties


def _all_gate_names(py_gates, pc_exes):
    """Concrete gate item names that can appear in a run (used for unknown-token checks)."""
    names = {
        "build-pc-tests", "env:preflight",
        "node:check:app.js", "node:check:i18n.js", "node:setting-intents",
        "node:setting-browser", "node:osc-multi-ui",
        "android:assembleStandardDebug", "android:assembleCompatDebug", "apk:integrity",
        "asan:configure", "asan:build",
    }
    for gate in py_gates:
        names.add(f"py:{gate}")
    for exe in pc_exes:
        names.add(f"exe:{exe}")
    return names


def _token_resolves(token, known_names):
    """Whether a filter token matches any known gate name (``py:name`` or bare ``name``)."""
    if token in known_names:
        return True
    if token.startswith("py:"):
        return token[3:] in {n[3:] for n in known_names if n.startswith("py:")}
    return f"py:{token}" in known_names


def _matches_filter(name, tokens):
    if name in tokens:
        return True
    if name.startswith("py:") and name[3:] in tokens:
        return True
    return False


def _should_run(name, only_set, skip_set):
    if only_set and not _matches_filter(name, only_set):
        return False
    if skip_set and _matches_filter(name, skip_set):
        return False
    return True


def _validate_filters(only_raw, skip_raw, known_names):
    """Validate --only/--skip raw values.

    Returns (only_set, skip_set, problems, overlap). ``problems`` is a list of
    human-readable strings (empty when the filters are valid); ``overlap`` lists
    tokens present in both --only and --skip.
    """
    only_set, only_empties = _parse_filter_tokens(only_raw)
    skip_set, skip_empties = _parse_filter_tokens(skip_raw)
    problems = []
    if only_empties or skip_empties:
        problems.append("empty token in --only/--skip (check stray commas or spaces)")
    unknown = sorted(t for t in (only_set | skip_set) if not _token_resolves(t, known_names))
    if unknown:
        problems.append("unknown gate name(s): " + ", ".join(unknown))
    overlap = sorted(only_set & skip_set)
    return only_set, skip_set, problems, overlap


def _missing_py_modules(modules):
    """Return module names not importable by the current interpreter."""
    missing = []
    for name in modules:
        if importlib.util.find_spec(name) is None:
            missing.append(name)
    return missing


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--fast", action="store_true", help="contracts + PC tests, no Android/browser")
    parser.add_argument("--full", action="store_true", help="everything (default when neither flag given)")
    parser.add_argument("--stress", action="store_true", help="enable high-intensity fuzz, soak & leak stress (RINCAST_STRESS=1)")
    parser.add_argument("--asan", action="store_true", help="also build & run core C++ test binaries with MSVC AddressSanitizer")
    parser.add_argument("--allow-skip", action="store_true", help="allow SKIP results to pass --full")
    parser.add_argument("--out", type=Path, default=OUT / "offline-gates-summary.json")
    parser.add_argument("--only", action="append", default=[],
                        help="comma-separated gate names to run (supports py:name or bare name)")
    parser.add_argument("--skip", action="append", default=[],
                        help="comma-separated gate names to skip (supports py:name or bare name)")
    parser.add_argument("--jobs", type=int, default=min(4, os.cpu_count() or 1),
                        help="max parallel workers for independent py:/node:/exe: checks (default: min(4, cpu_count))")
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error("--jobs must be >= 1")

    # Validate filters before anything runs so an unknown --only/--skip token fails
    # fast even when the Python interpreter is missing optional modules.
    known_names = _all_gate_names(PY_GATES, PC_EXES)
    only_set, skip_set, filter_problems, overlap = _validate_filters(args.only, args.skip, known_names)
    if filter_problems:
        print("FAIL: " + "; ".join(filter_problems), file=sys.stderr)
        print("available gates: " + ", ".join(sorted(known_names)), file=sys.stderr)
        return EXIT_CONFIG

    try:
        _validate_config(PY_GATES, GATE_ARGS)
    except ValueError as exc:
        print(f"FAIL: runner config invalid: {exc}", file=sys.stderr)
        return EXIT_CONFIG

    # Dependency preflight only when a py: gate is actually going to run.
    will_run_py = any(_should_run(f"py:{gate}", only_set, skip_set) for gate in PY_GATES)
    if will_run_py:
        missing = _missing_py_modules(REQUIRED_PY_MODULES)
        if missing:
            print("FAIL: missing Python module(s) required by py gates: " + ", ".join(missing),
                  file=sys.stderr)
            print(f"current interpreter: {sys.executable}", file=sys.stderr)
            print("Use C:\\Users\\wzy\\AppData\\Local\\Programs\\Python\\Python311\\python.exe",
                  file=sys.stderr)
            return EXIT_CONFIG

    if overlap:
        print(f"NOTE: gate(s) listed in both --only and --skip; --skip wins: "
              f"{', '.join(overlap)}")

    full = args.full or not args.fast
    test_env = dict(os.environ, RINCAST_STRESS="1") if args.stress else None

    log_dir = OUT / "offline-gates"
    log_dir.mkdir(parents=True, exist_ok=True)
    results = []

    # Build the PC tests and all shipping PC executables/drivers once; missing build tree turns the exe items into SKIPs.
    if BUILD.exists() and _should_run("build-pc-tests", only_set, skip_set):
        targets = [*PC_EXES, "rincast-streamer", "rincast-service", "rincast-capture-host",
                   "rincast-setup", "driver_rincast"]
        run_item("build-pc-tests",
                 ["cmake", "--build", str(BUILD), "--config", "Release", "--parallel", "--target", *targets],
                 REPO, results, log_dir, timeout=1800)

    independent_items = []
    for gate in PY_GATES:
        item_name = f"py:{gate}"
        if not _should_run(item_name, only_set, skip_set):
            continue
        independent_items.append((item_name, _gate_command(gate, GATE_ARGS, OUT), REPO))

    for js in NODE_CHECKS:
        item_name = f"node:check:{js}"
        if _should_run(item_name, only_set, skip_set):
            independent_items.append((item_name, ["node", "--check", f"pc/streamer/ui/{js}"], REPO))

    if _should_run("node:setting-intents", only_set, skip_set):
        independent_items.append(("node:setting-intents", ["node", "tools/test-setting-intents.mjs"], REPO))

    if args.jobs == 1 or len(independent_items) <= 1:
        for item_name, item_cmd, item_cwd in independent_items:
            run_item(item_name, item_cmd, item_cwd, results, log_dir)
    else:
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            futures = [
                pool.submit(_execute_item, item_name, item_cmd, item_cwd, log_dir)
                for item_name, item_cmd, item_cwd in independent_items
            ]
            for fut in futures:
                _, entry = fut.result()
                results.append(entry)

    # Advisory environment scan: WARNs are informative, only hard FAILs block the gate.
    if _should_run("env:preflight", only_set, skip_set):
        run_item("env:preflight", [sys.executable, "-I", "tools/preflight.py",
                                   "--json", str(OUT / "preflight.json")], REPO, results, log_dir,
                 timeout=600, advisory=True)

    exe_items = []
    for exe in PC_EXES:
        item_name = f"exe:{exe}"
        if not _should_run(item_name, only_set, skip_set):
            continue
        bin_path = BIN / f"{exe}.exe"
        exe_items.append((item_name, bin_path))

    # GPU tests share one adapter. Running vr-motion-test beside streamer-tests
    # produced attached=0 once; serialize the GPU executables.
    gpu_names = {"exe:rincast-streamer-tests", "exe:vr-motion-test"}
    gpu_items = [item for item in exe_items if item[0] in gpu_names]
    cpu_items = [item for item in exe_items if item[0] not in gpu_names]

    def run_exe(item_name, bin_path):
        if bin_path.exists():
            run_item(item_name, [str(bin_path)], BIN, results, log_dir, timeout=900, env=test_env)
        else:
            results.append({"name": item_name, "status": "SKIP", "seconds": 0,
                            "log": f"{bin_path} not built"})

    if args.jobs == 1 or len(cpu_items) <= 1:
        for item_name, bin_path in cpu_items:
            run_exe(item_name, bin_path)
    else:
        with ThreadPoolExecutor(max_workers=args.jobs) as pool:
            slots = []
            for item_name, bin_path in cpu_items:
                if bin_path.exists():
                    slots.append((
                        "fut",
                        pool.submit(_execute_item, item_name, [str(bin_path)], BIN, log_dir, 900, False, test_env),
                    ))
                else:
                    slots.append((
                        "entry",
                        {"name": item_name, "status": "SKIP", "seconds": 0,
                         "log": f"{bin_path} not built"},
                    ))
            for kind, payload in slots:
                if kind == "fut":
                    _, entry = payload.result()
                    results.append(entry)
                else:
                    results.append(payload)
    for item_name, bin_path in gpu_items:
        run_exe(item_name, bin_path)

    if args.asan:
        asan_build = REPO / "build/pc-asan"
        asan_bin = asan_build / "bin/Release"
        asan_targets = ["rincast-core-tests", "rincast-fuzz", "rincast-headset-tests",
                        "rincast-streamer-tests", "json-field-test", "hello-trust-test"]
        cfg_ok = True
        cache_file = asan_build / "CMakeCache.txt"
        cache_txt = cache_file.read_text(encoding="utf-8", errors="ignore") if cache_file.exists() else ""
        need_cfg = ("RINCAST_CORE_TESTS:BOOL=ON" not in cache_txt) or ("/EHsc /fsanitize=address" not in cache_txt)
        if need_cfg:
            cfg_ok = run_item("asan:configure",
                              ["cmake", "-S", str(REPO / "pc"), "-B", str(asan_build),
                               "-DRINCAST_CORE_TESTS=ON",
                               "-DRINCAST_SANITIZE=address",
                               "-DRINCAST_FUZZ=ON",
                               "-DCMAKE_CXX_FLAGS=/EHsc /fsanitize=address",
                               "-DCMAKE_C_FLAGS=/fsanitize=address"],
                              REPO, results, log_dir, timeout=600)
        if cfg_ok and run_item("asan:build",
                               ["cmake", "--build", str(asan_build), "--config", "Release",
                                "--parallel", "--target", *asan_targets],
                               REPO, results, log_dir, timeout=1800):
            asan_env = dict(os.environ, ASAN_OPTIONS="detect_leaks=0:halt_on_error=1")
            if args.stress:
                asan_env["RINCAST_STRESS"] = "1"
            if os.name == "nt":
                # Prepend MSVC Hostx64/x64 runtime dir so clang_rt.asan_dynamic-x86_64.dll resolves.
                vswhere = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / \
                    "Microsoft Visual Studio/Installer/vswhere.exe"
                asan_dirs = []
                if vswhere.exists():
                    try:
                        vs = subprocess.check_output(
                            [str(vswhere), "-latest", "-products", "*", "-property", "installationPath"],
                            encoding="utf-8", errors="replace", timeout=15).strip()
                        if vs:
                            for dll in sorted((Path(vs) / "VC/Tools/MSVC").glob("*/bin/Hostx64/x64/clang_rt.asan_dynamic-x86_64.dll"), reverse=True):
                                asan_dirs.append(str(dll.parent))
                                break
                    except (OSError, subprocess.SubprocessError):
                        pass
                if asan_dirs:
                    asan_env["PATH"] = os.pathsep.join(asan_dirs + [asan_env.get("PATH", "")])
            for exe in asan_targets:
                p = asan_bin / f"{exe}.exe"
                if not p.exists():
                    results.append({"name": f"asan:{exe}", "status": "SKIP", "seconds": 0,
                                    "log": f"{p} not built"})
                elif exe == "rincast-fuzz":
                    iters = "50000" if args.stress else "10000"
                    for mode in ("msg", "fec", "pacing", "chunk", "conn", "motion"):
                        run_item(f"asan:fuzz:{mode}", [str(p), mode, iters], asan_bin, results, log_dir,
                                 timeout=900, env=asan_env)
                else:
                    run_item(f"asan:{exe}", [str(p)], asan_bin, results, log_dir, timeout=900, env=asan_env)

    if full:
        if _should_run("node:setting-browser", only_set, skip_set):
            run_item("node:setting-browser", ["node", "tools/test-setting-browser.mjs", str(OUT)],
                     REPO, results, log_dir, timeout=900)
        if _should_run("node:osc-multi-ui", only_set, skip_set):
            run_item("node:osc-multi-ui", ["node", "tools/test-osc-multi-ui.mjs", str(OUT)],
                     REPO, results, log_dir, timeout=900)
        env = dict(os.environ, JAVA_HOME=JAVA_HOME, ANDROID_HOME=ANDROID_HOME)
        gradle = True
        compat_gradle = True
        if _should_run("android:assembleStandardDebug", only_set, skip_set):
            gradle = run_item("android:assembleStandardDebug",
                              ["cmd", "/c", "gradlew.bat", "--no-daemon", ":app:assembleStandardDebug",
                               "--offline", "--console=plain"],
                              REPO / "headset", results, log_dir, timeout=1800, env=env)
            results[-1]["cmd_env"] = f"JAVA_HOME={JAVA_HOME}"
        if _should_run("android:assembleCompatDebug", only_set, skip_set):
            compat_gradle = run_item("android:assembleCompatDebug",
                                     ["cmd", "/c", "gradlew.bat", "--no-daemon", ":app:assembleQuest1Debug",
                                      ":app:assembleNeo2Debug", "--offline", "--console=plain"],
                                     REPO / "headset", results, log_dir, timeout=1800, env=env)
            results[-1]["cmd_env"] = f"JAVA_HOME={JAVA_HOME}"
        if _should_run("apk:integrity", only_set, skip_set):
            if gradle:
                apk_cmd = [sys.executable, "-I", "tools/test-apk-integrity.py",
                           "--apk", str(REPO / "headset/app/build/outputs/apk/standard/debug/app-standard-debug.apk")]
                if compat_gradle:
                    apk_cmd += [
                        "--apk", str(REPO / "headset/app/build/outputs/apk/quest1/debug/app-quest1-debug.apk"),
                        "--apk", str(REPO / "headset/app/build/outputs/apk/neo2/debug/app-neo2-debug.apk"),
                    ]
                apk_cmd += ["--out", str(OUT / "apk-integrity.json")]
                run_item("apk:integrity", apk_cmd, REPO, results, log_dir)
            else:
                results.append({"name": "apk:integrity", "status": "SKIP", "seconds": 0,
                                "log": "skipped: Android build failed"})

    if not results:
        print("FAIL: no gate items matched the active --only/--skip filter")
        return 1
    failed = [r for r in results if r["status"] == "FAIL"]
    skipped = [r for r in results if r["status"] == "SKIP"]
    required_skips = skipped if not args.allow_skip else []
    width = max(len(r["name"]) for r in results)
    for r in results:
        print(f"{r['status']:4} {r['seconds']:7.1f}s  {r['name']:{width}}  {r['log'] if r['status'] != 'PASS' else ''}")
    print(f"\n{len(results) - len(failed) - len(skipped)} passed, {len(failed)} failed, {len(skipped)} skipped"
          f"  ({'--full' if full else '--fast'})")
    if required_skips:
        print(f"{'--full' if full else '--fast'} failed: required checks skipped (use --allow-skip only for an explicitly partial run)")
    summary = {"status": "FAIL" if failed or required_skips else "PASS", "results": results,
               "allowSkip": args.allow_skip}
    args.out.parent.mkdir(parents=True, exist_ok=True)
    args.out.write_text(json.dumps(summary, indent=2), encoding="utf-8")
    return 1 if failed or required_skips else 0


if __name__ == "__main__":
    sys.exit(main())
