#!/usr/bin/env python3
"""Contract tests for tools/run-offline-gates.py hardening.

Pure stdlib; runs under Python 3.11 and 3.13. No argument -> run all checks,
exit 0 on pass, 1 on failure. Covers:
  * _execute_item SKIP/PASS/FAIL semantics (exit 2 + SKIP: marker contract);
  * PY_GATES / GATE_ARGS config validation;
  * --only/--skip token parsing, resolution and unknown/empty-token validation;
  * gate command construction (--out scoped to the current gate);
  * missing-module preflight helper;
  * CLI end-to-end: unknown/empty tokens fail fast before any gate runs; --help ok;
  * static checks: the four edited exit-2 scripts carry SKIP: markers and keep
    their original EOL, and the runner no longer has the bare exit-2 -> SKIP branch.
"""
import importlib.util
import subprocess
import sys
import tempfile
from pathlib import Path

TOOLS = Path(__file__).resolve().parent
RUNNER = TOOLS / "run-offline-gates.py"

FAILURES = []


def check(label, cond, detail=""):
    if cond:
        print(f"PASS  {label}")
    else:
        print(f"FAIL  {label}  {detail}")
        FAILURES.append(label)


def load_runner():
    spec = importlib.util.spec_from_file_location("run_offline_gates_under_test", RUNNER)
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


def _write_fake(log_dir, body):
    script = log_dir / "fake_gate.py"
    script.write_text(body, encoding="utf-8", newline="\n")
    return script


def test_execute_item(mod):
    with tempfile.TemporaryDirectory() as td:
        log_dir = Path(td) / "logs"
        log_dir.mkdir()
        cases = [
            ("case-pass", "import sys; sys.exit(0)", "PASS", True),
            ("case-fail1", "import sys; print('boom'); sys.exit(1)", "FAIL", False),
            ("case-skip-stdout",
             "import sys; print('SKIP: missing input'); sys.exit(2)", "SKIP", True),
            ("case-fail-exit2",
             "import sys; print('usage error'); sys.exit(2)", "FAIL", False),
            ("case-skip-stderr",
             "import sys; print('SKIP: no sdk', file=sys.stderr); sys.exit(2)", "SKIP", True),
            ("case-nonmarker",
             "import sys; print('SKIPPED: x'); sys.exit(2)", "FAIL", False),
        ]
        for label, body, status, ok in cases:
            script = _write_fake(log_dir, body)
            res_ok, entry = mod._execute_item(label, [sys.executable, str(script)],
                                              mod.REPO, log_dir)
            check(label, entry["status"] == status and res_ok == ok and entry["seconds"] is not None,
                  f"got status={entry['status']} ok={res_ok}")
            check(label + " log written", Path(entry["log"]).exists())


def test_config(mod):
    mod._validate_config(["a", "b"], {"a": ["--out"]})
    check("valid config passes", True)
    try:
        mod._validate_config(["a", "a"], {})
        check("duplicate PY_GATES names rejected", False)
    except ValueError:
        check("duplicate PY_GATES names rejected", True)
    try:
        mod._validate_config(["a"], {"zzz": ["--out"]})
        check("unknown GATE_ARGS key rejected", False)
    except ValueError:
        check("unknown GATE_ARGS key rejected", True)


def test_filters(mod):
    names = mod._all_gate_names(mod.PY_GATES, mod.PC_EXES)

    toks, empties = mod._parse_filter_tokens(["py:a, b", " c,"])
    check("parse tokens", toks == {"py:a", "b", "c"}, str(toks))
    check("parse empties", empties == [""], str(empties))

    check("resolve py: gate", mod._token_resolves("py:audit_mutations", names))
    check("resolve bare gate", mod._token_resolves("audit_mutations", names))
    check("resolve exe gate", mod._token_resolves("exe:rincast-core-tests", names))
    check("unknown bare rejected", not mod._token_resolves("nope-nope", names))
    check("unknown py: rejected", not mod._token_resolves("py:nope-nope", names))

    _, _, problems, overlap = mod._validate_filters(["audit_mutations"], ["logpair"], names)
    check("valid filters no problems", problems == [], str(problems))
    check("overlap empty", overlap == [])

    _, _, problems, _ = mod._validate_filters(["py:audit_mutations, ghost-gate"], [], names)
    check("unknown token reported", any("ghost-gate" in p for p in problems), str(problems))

    _, _, problems, _ = mod._validate_filters([","], [], names)
    check("empty token reported", any("empty token" in p for p in problems), str(problems))

    _, _, _, overlap = mod._validate_filters(["audit_mutations"], ["audit_mutations"], names)
    check("overlap detected", overlap == ["audit_mutations"], str(overlap))

    check("should_run only match", mod._should_run("py:audit_mutations", {"audit_mutations"}, set()))
    check("should_run skip wins",
          not mod._should_run("py:audit_mutations", {"audit_mutations"}, {"audit_mutations"}))
    check("should_run only non-match excluded",
          not mod._should_run("py:logpair", {"audit_mutations"}, set()))


def test_gate_command(mod):
    cmd = mod._gate_command("logpair", mod.GATE_ARGS, mod.OUT)
    check("cmd interpreter + -I", cmd[0] == sys.executable and cmd[1] == "-I", str(cmd))
    check("cmd selftest flag bare", "--selftest" in cmd)
    cmd2 = mod._gate_command("test-bounds-sync", mod.GATE_ARGS, mod.OUT)
    check("--out paired with this gate's json",
          cmd2[-2] == "--out" and cmd2[-1].endswith("test-bounds-sync.json"), str(cmd2))


def test_missing_modules(mod):
    check("stdlib module reported present", mod._missing_py_modules(["os"]) == [])
    check("fake module reported missing",
          mod._missing_py_modules(["definitely_not_a_module_xyz"]) == ["definitely_not_a_module_xyz"])


CRLF_FILES = ["audit_mutations.py", "logpair.py", "test-apk-integrity.py"]
LF_FILES = ["test-assetbaker-charset.py"]


def _bytes(name):
    return (TOOLS / name).read_bytes()


def test_static_scripts():
    for name in CRLF_FILES:
        data = _bytes(name)
        check(f"{name} no BOM", data[:3] != b"\xef\xbb\xbf")
        check(f"{name} has CRLF", b"\r\n" in data)
        lone_lf = data.count(b"\n") - data.count(b"\r\n")
        check(f"{name} no lone LF", lone_lf == 0, f"lone={lone_lf}")
        check(f"{name} carries SKIP: marker", b"SKIP:" in data)
    for name in LF_FILES:
        data = _bytes(name)
        check(f"{name} no BOM", data[:3] != b"\xef\xbb\xbf")
        check(f"{name} LF only", b"\r\n" not in data)
        check(f"{name} carries SKIP: marker", b"SKIP:" in data)

    runner_data = RUNNER.read_bytes()
    check("runner no BOM", runner_data[:3] != b"\xef\xbb\xbf")
    check("runner LF only", b"\r\n" not in runner_data)

    am = _bytes("audit_mutations.py").decode("utf-8")
    check("audit anchor-drift path downgraded to return 1", "return 1" in am and am.count("return 2") == 1)


def test_runner_static():
    src = RUNNER.read_text(encoding="utf-8")
    check("runner has skip-marker helper", "_has_skip_marker" in src)
    check("runner labels unmarked exit 2 as FAIL", "no SKIP: marker; treated as FAIL" in src)
    check("runner dropped bare exit-2 -> SKIP branch",
          "if returncode == 2:\n            log_path.write_text" not in src)


def test_cli_end_to_end():
    base = [sys.executable, str(RUNNER)]
    r = subprocess.run(base + ["--only", "definitely-not-a-gate"], capture_output=True,
                       text=True, timeout=60)
    out = r.stdout + r.stderr
    check("unknown --only exits nonzero", r.returncode != 0, f"rc={r.returncode}")
    check("unknown --only names the problem", "unknown gate name" in out, out)

    r2 = subprocess.run(base + ["--only", ","], capture_output=True, text=True, timeout=60)
    check("empty token exits nonzero", r2.returncode != 0, f"rc={r2.returncode}")

    r3 = subprocess.run(base + ["--only", "py:ghost-gate"], capture_output=True,
                        text=True, timeout=60)
    check("unknown py: token exits nonzero",
          r3.returncode != 0 and "unknown gate name" in (r3.stdout + r3.stderr))

    r4 = subprocess.run(base + ["--help"], capture_output=True, text=True, timeout=60)
    check("--help exits 0", r4.returncode == 0, f"rc={r4.returncode}")


def main():
    mod = load_runner()
    test_config(mod)
    test_filters(mod)
    test_gate_command(mod)
    test_missing_modules(mod)
    test_execute_item(mod)
    test_static_scripts()
    test_runner_static()
    test_cli_end_to_end()
    if FAILURES:
        print(f"\n{len(FAILURES)} check(s) failed: {FAILURES}")
        return 1
    print("\nall offline-runner contract checks passed")
    return 0


if __name__ == "__main__":
    sys.exit(main())
