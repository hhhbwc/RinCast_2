#!/usr/bin/env python3
r"""
Offline deterministic tests for assetbaker --check-charset, --sync-charset, and --strings.
Verifies:
  1. UTF-8 extraction across all 7 UI languages (en, zh-CN, zh-TW, de, es, fr, ja).
  2. Comments (// and /* */), char literals ('"'), escaped quotes (\"), raw strings, and \uXXXX escapes.
  3. Missing characters trigger non-zero exit + explicit U+XXXX report in both --check-charset and bake --strings mode.
  4. --sync-charset preserves existing charset entries, merges only missing non-ASCII codepoints, and reaches 100% pass.
  5. Optional live check against repo strings.cpp + charset.txt when present.
"""

import argparse
import os
import subprocess
import sys
import tempfile


SAMPLE_STRINGS_CPP = r'''
// Line comment with CJK that MUST NOT be extracted: 龍鳳
/* Block comment with accents/CJK that MUST NOT be extracted: 龜麒麟 äöü */
#include "app/strings.h"

struct Entry { const char* k; const char* v; };
static const char kQuote = '"';

const Entry kEn[] = {
    {"title", "RinCast VR 100%"},
    {"dash", "Sharp\u2014Clear"},
};
const Entry kZhCN[] = {
    {"title", "清晰度 \"极速\" 模式"},
    {"raw", R"(降噪)"},
};
const Entry kZhTW[] = {
    {"title", "繁體設定"},
};
const Entry kJa[] = {
    {"title", "設定・アプリ"},
};
const Entry kDe[] = {
    {"title", "Schärfe Größe Übung"},
};
const Entry kEs[] = {
    {"title", "Señal rápida"},
};
const Entry kFr[] = {
    {"title", "Cœur façade été"},
};
'''

EXPECTED_NON_ASCII = set(
    "—"                     # \u2014
    "清晰度极速模式"          # zh-CN
    "降噪"                  # raw string
    "繁體設定"              # zh-TW
    "設定・アプリ"            # ja
    "äößÜ"                  # de
    "ñá"                    # es
    "œçé"                   # fr
)

FORBIDDEN_FROM_COMMENTS = set("龍鳳龜麒麟")


def find_assetbaker(repo_root, explicit_path):
    if explicit_path:
        return explicit_path
    candidates = [
        os.path.join(repo_root, "build", "pc", "bin", "Release", "assetbaker.exe"),
        os.path.join(repo_root, "tools", "assetbaker", "build", "Release", "assetbaker.exe"),
        os.path.join(repo_root, "tools", "assetbaker", "build", "Debug", "assetbaker.exe"),
        os.path.join(repo_root, "tools", "assetbaker", "build", "assetbaker.exe"),
        os.path.join(repo_root, "tools", "assetbaker", "build", "assetbaker"),
    ]
    for path in candidates:
        if os.path.isfile(path):
            return path
    return None


def run(cmd):
    return subprocess.run(cmd, capture_output=True, text=True, encoding="utf-8", errors="replace")


def main():
    if hasattr(sys.stdout, "reconfigure"):
        sys.stdout.reconfigure(encoding="utf-8", errors="replace")
    if hasattr(sys.stderr, "reconfigure"):
        sys.stderr.reconfigure(encoding="utf-8", errors="replace")

    parser = argparse.ArgumentParser(description="Test assetbaker charset scanning and validation.")
    parser.add_argument("--assetbaker", help="Path to compiled assetbaker executable")
    parser.add_argument("--skip-repo-check", action="store_true", help="Skip checking real repo strings.cpp/charset.txt")
    args = parser.parse_args()

    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    exe = find_assetbaker(repo_root, args.assetbaker)
    if not exe or not os.path.isfile(exe):
        print(f"SKIP: assetbaker executable not found (pass --assetbaker <path>). Checked under {repo_root}")
        sys.stdout.flush()
        sys.exit(2)

    with tempfile.TemporaryDirectory(prefix="assetbaker_charset_test_") as tmp:
        strings_path = os.path.join(tmp, "strings.cpp")
        charset_path = os.path.join(tmp, "charset.txt")
        with open(strings_path, "w", encoding="utf-8") as f:
            f.write(SAMPLE_STRINGS_CPP)
        # Deliberately omit several chars ("清晰度", "œ", "—", etc.) while keeping a pre-existing custom char "★"
        with open(charset_path, "w", encoding="utf-8") as f:
            f.write("★繁體設定äöß\n")

        # 1. --check-charset must fail non-zero and report missing chars (and never comment-only chars)
        r1 = run([exe, "--check-charset", strings_path, charset_path])
        assert r1.returncode != 0, f"Expected non-zero exit on missing chars, got 0. stdout={r1.stdout}"
        assert "U+6E05" in r1.stderr and "U+2014" in r1.stderr, f"Missing expected U+XXXX codes in stderr: {r1.stderr}"
        for forbidden in FORBIDDEN_FROM_COMMENTS:
            assert forbidden not in r1.stderr, f"Comment-only char '{forbidden}' leaked into report: {r1.stderr}"
        print("[PASS] 1. --check-charset detects missing chars and ignores comments")

        # 2. Bake mode with --strings (without --update-charset) must fail closed before baking
        r2 = run([exe, "no_fonts", "no_icon.ttf", "no_cp.txt", tmp, charset_path, "--strings", strings_path])
        assert r2.returncode != 0, f"Expected bake --strings to fail closed when charset is incomplete"
        assert "U+6E05" in r2.stderr and "--update-charset" in r2.stderr, f"Unexpected stderr: {r2.stderr}"
        print("[PASS] 2. Bake mode with --strings fails closed on missing charset characters")

        # 3. --sync-charset merges missing non-ASCII while preserving pre-existing characters
        r3 = run([exe, "--sync-charset", strings_path, charset_path])
        assert r3.returncode == 0, f"--sync-charset failed: {r3.stderr}"
        with open(charset_path, "r", encoding="utf-8") as f:
            synced = set(c for c in f.read() if ord(c) > 127)
        assert "★" in synced, "Pre-existing character '★' was lost during --sync-charset"
        missing_after = EXPECTED_NON_ASCII - synced
        assert not missing_after, f"Expected chars still missing after sync: {missing_after}"
        leaked = FORBIDDEN_FROM_COMMENTS & synced
        assert not leaked, f"Comment-only chars leaked into charset.txt: {leaked}"
        print("[PASS] 3. --sync-charset extracts all 7-language chars, preserves existing, ignores comments")

        # 4. --check-charset now passes with exit code 0
        r4 = run([exe, "--check-charset", strings_path, charset_path])
        assert r4.returncode == 0, f"Expected --check-charset to pass after sync, got {r4.returncode}: {r4.stderr}"
        print("[PASS] 4. --check-charset passes (exit 0) after sync")

        # 5. Re-running --sync-charset is idempotent
        before_bytes = open(charset_path, "rb").read()
        r5 = run([exe, "--sync-charset", strings_path, charset_path])
        assert r5.returncode == 0, f"Idempotent --sync-charset failed: {r5.stderr}"
        assert open(charset_path, "rb").read() == before_bytes, "Idempotent --sync-charset modified file"
        print("[PASS] 5. --sync-charset is idempotent")

    # 6. Optional live check on actual repo files
    if not args.skip_repo_check:
        real_strings = os.path.join(repo_root, "headset", "app", "src", "main", "cpp", "app", "strings.cpp")
        real_charset = os.path.join(repo_root, "headset", "app", "src", "main", "assets", "ui", "charset.txt")
        if os.path.isfile(real_strings) and os.path.isfile(real_charset):
            r6 = run([exe, "--check-charset", real_strings, real_charset])
            assert r6.returncode == 0, f"Repo charset check failed:\n{r6.stdout}\n{r6.stderr}"
            print(f"[PASS] 6. Real repo check: {r6.stdout.strip()}")

    print("\nALL ASSETBAKER CHARSET TESTS PASSED!")


if __name__ == "__main__":
    main()

