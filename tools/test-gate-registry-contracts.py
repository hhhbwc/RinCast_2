#!/usr/bin/env python3
"""Meta gate: every offline contract ``test-*.py`` in tools/ must be registered in
``PY_GATES`` of ``run-offline-gates.py`` (or explicitly listed in ``EXEMPT`` with a
non-empty reason). This catches:

  * a new contract script added to tools/ but forgotten in the runner's PY_GATES list;
  * a zombie exemption (EXEMPT names a file that no longer exists);
  * an exemption for a gate that is already registered in PY_GATES;
  * an exemption entry whose reason is empty/whitespace.

Subdirectory helper scripts (e.g. ``tools/pose-probe/test-history.py``) are not runner
gates and are intentionally out of scope: PY_GATES only references ``tools/<gate>.py``
at the tools root.

Run bare: ``python tools/test-gate-registry-contracts.py`` (exit 0 = pass, 1 = fail).
Self-test: ``python tools/test-gate-registry-contracts.py --selftest``.
"""
import argparse
import re
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
TOOLS = Path(__file__).resolve().parent
RUNNER = TOOLS / "run-offline-gates.py"

# Gates intentionally not listed in PY_GATES. Each entry needs a concrete, non-empty
# reason. New gates added in parallel (test-installer-runtime-contracts,
# test-offline-runner-contracts, and this very file) are registered by the main
# controller and are deliberately NOT exempt here.
EXEMPT = {
    "test-apk-integrity": (
        "Invoked by the runner as the `apk:integrity` item with --apk/--out arguments "
        "(see the apk:integrity branch in run-offline-gates.py); it cannot run bare."
    ),
}

_PY_GATES_RE = re.compile(r"PY_GATES\s*=\s*\[(.*?)\]", re.S)
_QUOTED_RE = re.compile(r"['\"]([^'\"]+)['\"]")


def parse_py_gates(runner_text: str) -> set:
    """Extract the PY_GATES name set without importing the runner module."""
    match = _PY_GATES_RE.search(runner_text)
    if not match:
        raise AssertionError("PY_GATES = [ ... ] list not found in run-offline-gates.py")
    return set(_QUOTED_RE.findall(match.group(1)))


def existing_gate_files(tools_dir: Path) -> list:
    """Root-level ``test-*.py`` / ``test_*.py`` contract scripts (mjs excluded)."""
    names = set()
    for pattern in ("test-*.py", "test_*.py"):
        for path in tools_dir.glob(pattern):
            if path.is_file():
                names.add(path.name)
    return sorted(names)


def check(registered: set, existing_files: list, exempt: dict) -> list:
    """Return a list of human-readable problems; empty list means the registry is consistent.

    ``registered``: gate stems present in PY_GATES.
    ``existing_files``: root-level contract script file names (e.g. ``test-foo.py``).
    ``exempt``: mapping stem -> reason.
    """
    problems = []
    existing = {Path(name).stem for name in existing_files}
    existing_names = set(existing_files)

    for fname in sorted(existing_files):
        stem = Path(fname).stem
        if stem in registered:
            continue
        reason = exempt.get(stem)
        if reason is None:
            problems.append(
                f"unregistered gate '{stem}': tools/{fname} is neither in PY_GATES "
                "nor listed in EXEMPT"
            )
        elif not str(reason).strip():
            problems.append(f"exempt gate '{stem}' has an empty exemption reason")

    for stem, reason in exempt.items():
        fname = f"{stem}.py"
        if fname not in existing_names:
            problems.append(
                f"exempt gate '{stem}' does not exist on disk (zombie exemption)"
            )
        elif stem in registered:
            problems.append(
                f"exempt gate '{stem}' is already registered in PY_GATES; remove it from EXEMPT"
            )
        if not str(reason).strip():
            problems.append(f"exempt gate '{stem}' has an empty exemption reason")

    return problems


def _selftest() -> int:
    def expect(label: str, problems: list, expected: bool) -> None:
        got = bool(problems)
        if got != expected:
            print(f"FAIL: {label}: expected problems={expected}, got {problems}")
            return False
        print(f"PASS: {label}")
        return True

    ok = True

    # 1. An unregistered, non-exempt contract script must be rejected.
    ok &= expect(
        "unregistered gate rejected",
        check({"registered-one"}, ["test-registered-one.py", "test-orphan.py"], {}),
        True,
    )

    # 2. An empty/whitespace exemption reason must be rejected.
    ok &= expect(
        "empty exemption reason rejected",
        check(set(), ["test-foo.py"], {"test-foo": "   "}),
        True,
    )

    # 3. A zombie exemption (exempt stem with no on-disk file) must be rejected.
    ok &= expect(
        "zombie exemption rejected",
        check(set(), ["test-foo.py"], {"test-ghost": "legit reason"}),
        True,
    )

    # 4. An exempt stem that is already registered must be rejected.
    ok &= expect(
        "registered-but-exempt rejected",
        check({"test-foo"}, ["test-foo.py"], {"test-foo": "reason"}),
        True,
    )

    # 5. Clean registry: everything registered, no exempt -> no problems.
    ok &= expect(
        "clean registry passes",
        check({"test-registered-one"}, ["test-registered-one.py"], {}),
        False,
    )

    # 6. A real exemption with a concrete reason, file present, unregistered -> passes.
    ok &= expect(
        "valid exemption passes",
        check(set(), ["test-apk-integrity.py"], EXEMPT),
        False,
    )

    # 7. Missing reason AND zombie both surface for the same stem.
    problems = check(set(), ["test-foo.py"], {"test-ghost": ""})
    ok &= expect(
        "zombie + empty reason both reported",
        problems,
        True,
    )

    if not ok:
        print("FAIL: gate-registry self-test detected a broken check()")
        return 1
    print("PASS: gate-registry self-test: all negative-mutation cases rejected")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--selftest", action="store_true", help="run synthetic registry checks")
    args = parser.parse_args()

    if args.selftest:
        return _selftest()

    try:
        runner_text = RUNNER.read_text(encoding="utf-8")
    except OSError as exc:
        print(f"FAIL: cannot read runner registry: {RUNNER}: {exc}")
        return 1

    registered = parse_py_gates(runner_text)
    existing = existing_gate_files(TOOLS)
    problems = check(registered, existing, EXEMPT)

    for problem in problems:
        print(f"FAIL: {problem}")
    if problems:
        print(f"\n{len(problems)} gate-registry problem(s)")
        return 1

    print(
        f"PASS: all {len(existing)} root-level contract scripts are registered or "
        f"exempt ({len(registered)} in PY_GATES, {len(EXEMPT)} exempt)"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
