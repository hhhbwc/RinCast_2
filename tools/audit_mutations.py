"""Main-agent audit: evaluate ALL mutation rows in test-pc-runtime-contracts.py without early exit.

Unlike the gated contract test, which returns 1 on the first stale or unrejected
mutation, this harness collects every row and reports totals, so the audit can
distinguish stale needles from unrejected regressions and settle the exit code
from the full counts.

REPO is resolved relative to this file; no absolute drive path is hardcoded.
"""
import sys
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent
SCRIPT = REPO / "tools" / "test-pc-runtime-contracts.py"

OLD_LOOP = """    for label, mutated, original, fn in mutations:
        if mutated == original:
            print(f"FAIL: mutation '{label}' did not modify source (stale needle)")
            return 1
        if fn(mutated):
            print(f"FAIL: mutation '{label}' was not rejected")
            return 1
"""

NEW_LOOP = """    AUDIT_STALE = []
    AUDIT_UNREJECTED = []
    AUDIT_TOTAL = len(mutations)
    for label, mutated, original, fn in mutations:
        if mutated == original:
            AUDIT_STALE.append(label)
            continue
        if fn(mutated):
            AUDIT_UNREJECTED.append(label)
    for stale in AUDIT_STALE:
        print(f"FAIL: mutation '{stale}' did not modify source (stale needle)")
    for unrejected in AUDIT_UNREJECTED:
        print(f"FAIL: mutation '{unrejected}' was not rejected")
    print(f"AUDIT_MUTATIONS total={AUDIT_TOTAL} stale={len(AUDIT_STALE)} unrejected={len(AUDIT_UNREJECTED)}")
    import sys as _sys
    _sys.stdout.flush()
    if AUDIT_STALE or AUDIT_UNREJECTED:
        return 1
"""


def main():
    if not SCRIPT.exists():
        print(f"SKIP: contract script not found: {SCRIPT}")
        sys.stdout.flush()
        return 2
    text = SCRIPT.read_text(encoding="utf-8")
    anchor_count = text.count(OLD_LOOP)
    if anchor_count != 1:
        print(
            f"AUDIT_MUTATIONS: mutation loop anchor count={anchor_count} (expected 1); "
            "test-pc-runtime-contracts.py main loop drifted, update OLD_LOOP in this harness",
            file=sys.stderr,
        )
        return 1
    patched = text.replace(OLD_LOOP, NEW_LOOP)
    ns = {"__name__": "audited_contracts", "__file__": str(SCRIPT)}
    exec(compile(patched, str(SCRIPT), "exec"), ns)
    rc = ns["main"]()
    print(f"audit main() rc={rc}")
    return rc


if __name__ == "__main__":
    sys.exit(main())
