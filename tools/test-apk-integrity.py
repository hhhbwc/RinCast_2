#!/usr/bin/env python3
"""Offline APK integrity gate using Android AXML and LLVM ELF readers."""
import argparse
import binascii
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zlib
import zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent

LEGACY_NSC_ENTRY = "res/xml/network_security_config.xml"
NSC_LEGACY_REF = "@xml/network_security_config"
# A valid resource reference is exactly an @0x........ hex id; bare @7f030000 or
# partial ids must NOT be accepted (fail-closed).
RESOURCE_ID_RE = re.compile(r"@0x([0-9a-fA-F]{8})")
# Anchored at line start (optional leading whitespace): a resource mention mid-line
# must not be parsed as a resource declaration.
_RESOURCE_LINE = re.compile(r"^\s*resource\s+(0x[0-9a-fA-F]{8})\s")
# Only XML file entries are NSC candidates; other resource types must be ignored.
_FILE_ENTRY = re.compile(r"\(file\)\s+(\S+)\s+type=XML")
NSC_MARKER = b"network-security-config"

# Exceptions that a corrupted / non-conforming APK may raise; the gate records them
# as problems instead of letting them bubble up as a traceback.
BAD_APK_EXC = (OSError, zipfile.BadZipFile, zipfile.LargeZipFile, KeyError,
                NotImplementedError, RuntimeError, EOFError, subprocess.SubprocessError,
                zlib.error, binascii.Error)


def find_tool(name, sdk, relative):
    local = shutil.which(name)
    if local:
        return local
    candidates = sdk.glob(relative)
    found = sorted((p for p in candidates if p.is_file()), reverse=True)
    return str(found[0]) if found else None


def write_result(path, status, apk, version, problems, **extra):
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(json.dumps({"status": status, "apk": str(apk), "version": version,
                                "problems": problems, **extra}, indent=2), encoding="utf-8")


def parse_xmltree(tree):
    nodes, stack = [], []
    for line in tree.splitlines():
        element = re.match(r"^(\s*)E:\s+([\w.-]+)", line)
        if element:
            indent, name = len(element.group(1)), element.group(2)
            while stack and stack[-1]["indent"] >= indent:
                stack.pop()
            node = {"name": name, "parent": stack[-1] if stack else None,
                    "attrs": {}, "children": [], "indent": indent}
            if stack:
                stack[-1]["children"].append(node)
            nodes.append(node)
            stack.append(node)
            continue
        attr = re.match(r'^\s*A:\s+(?:https?://schemas\.android\.com/apk/res/android:)?([\w:.-]+)(?:\([^)]*\))?=(?:"([^"]*)"|(\S+))', line)
        if attr and stack:
            stack[-1]["attrs"][attr.group(1).removeprefix("android:")] = attr.group(2) if attr.group(2) is not None else attr.group(3)
    return nodes


def resource_id_from_ref(ref):
    """Normalize an @0x........ resource reference to a lowercase id hex.

    Returns None for anything else (name forms, bare hex, partial ids, junk).
    """
    if not ref:
        return None
    m = RESOURCE_ID_RE.fullmatch(ref)
    return m.group(1).lower() if m else None


def parse_resource_file_map(dump_text):
    """Parse `aapt2 dump resources` output into {id_hex: {entry paths}}.

    Pairs each `resource 0x....... name` line with the following `(file) ... type=XML`
    line(s) until the next resource line; tolerant of extra config/type suffixes and
    multiple config lines for the same resource.
    """
    entries = {}
    current = None
    for line in dump_text.splitlines():
        res = _RESOURCE_LINE.search(line)
        if res:
            current = res.group(1).lower().removeprefix("0x")
            continue
        if current is not None:
            fm = _FILE_ENTRY.search(line)
            if fm:
                entries.setdefault(current, set()).add(fm.group(1))
    return entries


def dump_resources(aapt2, apk_path):
    proc = subprocess.run([aapt2, "dump", "resources", str(apk_path)],
                          capture_output=True, encoding="utf-8", errors="replace", timeout=60)
    if proc.returncode:
        raise subprocess.SubprocessError(
            "aapt2 dump resources failed: " + (proc.stderr.strip() or proc.stdout.strip())[:300])
    return proc.stdout


def nsc_entry_is_xml(blob):
    """Lightweight check: non-empty entry carrying the network-security-config marker."""
    if not blob:
        return False
    if NSC_MARKER in blob:
        return True
    return NSC_MARKER.decode("utf-8").encode("utf-16-le") in blob


def resolve_nsc_entry(ref, names, dump_resources_fn):
    """Resolve the networkSecurityConfig reference.

    Returns (entry, problem): exactly one is set. Fail-closed: only the exact legacy
    name reference @xml/network_security_config falls back to the legacy
    res/xml/network_security_config.xml path; every other reference must be a full
    @0x........ resource id resolved through the APK resource table. Anything else
    (junk paths, bare hex, partial ids, unknown name forms) is reported as a problem
    instead of silently falling back to the legacy entry.
    """
    if ref == NSC_LEGACY_REF:
        if LEGACY_NSC_ENTRY not in names:
            return None, f"APK: {LEGACY_NSC_ENTRY} missing"
        return LEGACY_NSC_ENTRY, None
    nsc_id = resource_id_from_ref(ref)
    if nsc_id is None:
        return None, (f"APK: networkSecurityConfig reference {ref!r} is neither the legacy "
                      f"{NSC_LEGACY_REF} nor a full @0x........ resource id")
    try:
        entries = parse_resource_file_map(dump_resources_fn())
    except BAD_APK_EXC as exc:
        return None, f"APK: networkSecurityConfig resource @0x{nsc_id} resource table unavailable: {exc}"
    mapped = sorted(entries.get(nsc_id, ()))
    if not mapped:
        return None, f"APK: networkSecurityConfig resource @0x{nsc_id} unresolved in resource table"
    # Every mapped entry must be present in the APK; do not stop at mapped[0].
    missing = [entry for entry in mapped if entry not in names]
    if missing:
        return None, f"APK: networkSecurityConfig resource @0x{nsc_id} -> {', '.join(missing)} missing"
    return mapped[0], None


def inspect_apk(apk_path, version, aapt2, readelf, flavor=None):
    problems = []
    is_legacy_pico = flavor == "neo2"
    with tempfile.TemporaryDirectory(prefix="rincast-apk-") as tmp, zipfile.ZipFile(apk_path) as apk:
        names = set(apk.namelist())
        lib_candidates = sorted(n for n in names
                                if re.fullmatch(r"lib/[^/]+/librincast\.so", n))
        if not any(n.startswith("assets/licenses/") for n in names):
            problems.append("assets/licenses/ missing")
        if "AndroidManifest.xml" not in names:
            problems.append("AndroidManifest.xml missing")
        else:
            proc = subprocess.run([aapt2, "dump", "xmltree", str(apk_path), "--file", "AndroidManifest.xml"],
                                  capture_output=True, encoding="utf-8", errors="replace", timeout=60)
            if proc.returncode:
                problems.append("AndroidManifest: aapt2 rejected the binary XML: " +
                                (proc.stderr.strip() or proc.stdout.strip())[:500])
            else:
                nodes = parse_xmltree(proc.stdout)
                manifest = next((n for n in nodes if n["name"] == "manifest" and n["parent"] is None), None)
                if manifest is None:
                    problems.append("AndroidManifest: root manifest element missing")
                else:
                    if manifest["attrs"].get("package") != "app.rincast.vr":
                        problems.append("AndroidManifest: package must be app.rincast.vr")
                    vname = manifest["attrs"].get("versionName", "")
                    if vname != version and not vname.startswith(f"{version} ("):
                        problems.append(f"AndroidManifest: versionName must match {version} (got {vname!r})")
                application = None if manifest is None else next(
                    (n for n in manifest["children"] if n["name"] == "application"), None)
                app_meta = {}
                if manifest is not None and application is None:
                    problems.append("AndroidManifest: application element missing")
                elif application is not None:
                    if application["attrs"].get("allowBackup") != "false":
                        problems.append("AndroidManifest: allowBackup must be false")
                    nsc_ref = application["attrs"].get("networkSecurityConfig")
                    if nsc_ref is None:
                        problems.append("AndroidManifest: networkSecurityConfig attribute missing")
                    else:
                        nsc_entry, nsc_problem = resolve_nsc_entry(
                            nsc_ref, names, lambda: dump_resources(aapt2, apk_path))
                        if nsc_problem:
                            problems.append(nsc_problem)
                        else:
                            try:
                                blob = apk.read(nsc_entry)
                                if not nsc_entry_is_xml(blob):
                                    problems.append(
                                        f"APK: networkSecurityConfig entry {nsc_entry} is not a network-security-config XML")
                            except BAD_APK_EXC as exc:
                                problems.append(f"APK: networkSecurityConfig entry {nsc_entry} unreadable: {exc}")
                    for child in application["children"]:
                        if child["name"] == "meta-data" and "name" in child["attrs"]:
                            app_meta.setdefault(child["attrs"]["name"], set()).add(child["attrs"].get("value"))
                if flavor is None:
                    # Only the Neo 2 flavor (Android 8.1, no OpenXR) is legacy 32-bit PICO:
                    # pvr.app.type == "vr", com.pvr.instructionset == "32", and no pvr.sdk.version.
                    is_legacy_pico = (
                        app_meta.get("pvr.app.type") == {"vr"}
                        and app_meta.get("com.pvr.instructionset") == {"32"}
                        and "pvr.sdk.version" not in app_meta
                    )
                permissions = {n["attrs"].get("name") for n in nodes
                               if n["name"] == "uses-permission" and n["parent"] is manifest}
                for permission in ("android.permission.INTERNET", "android.permission.RECORD_AUDIO"):
                    if permission not in permissions:
                        problems.append(f"AndroidManifest: permission {permission} missing")
                main_activity = next((n for n in nodes if n["name"] == "activity"
                                      and n["attrs"].get("name") == "app.rincast.vr.MainActivity"
                                      and n["attrs"].get("exported") == "true"
                                      and n["parent"] is application), None)
                launch_filters = [] if main_activity is None else [
                    n for n in main_activity["children"] if n["name"] == "intent-filter"]
                required_categories = {"android.intent.category.LAUNCHER", "com.oculus.intent.category.VR",
                                        "com.htc.intent.category.VRAPP",
                                        "org.khronos.openxr.intent.category.IMMERSIVE_HMD"}
                needed_categories = ({"android.intent.category.LAUNCHER"}
                                     if is_legacy_pico else required_categories)
                valid_launcher = any(
                    "android.intent.action.MAIN" in {c["attrs"].get("name") for c in f["children"] if c["name"] == "action"}
                    and needed_categories <= {c["attrs"].get("name") for c in f["children"] if c["name"] == "category"}
                    for f in launch_filters)
                if main_activity is None:
                    problems.append("AndroidManifest: exported MainActivity missing")
                if not valid_launcher:
                    if is_legacy_pico:
                        problems.append("AndroidManifest: legacy PICO MAIN intent-filter must include LAUNCHER")
                    else:
                        problems.append("AndroidManifest: one MAIN intent-filter must include LAUNCHER, Quest, HTC and OpenXR categories")
        expected_lib = ("lib/armeabi-v7a/librincast.so"
                        if is_legacy_pico else "lib/arm64-v8a/librincast.so")
        if expected_lib not in lib_candidates:
            problems.append(f"{expected_lib} missing")
        for extra_lib in lib_candidates:
            if extra_lib != expected_lib:
                problems.append(f"{extra_lib}: unexpected ABI library (expected only {expected_lib})")
        required_deps = ("liblog.so", "libandroid.so", "libEGL.so", "libGLESv3.so", "libmediandk.so")
        for idx, lib_name in enumerate(lib_candidates):
            native = Path(tmp) / f"librincast_{idx}.so"
            native.write_bytes(apk.read(lib_name))
            proc = subprocess.run([readelf, "-h", "-d", str(native)], capture_output=True,
                                  encoding="utf-8", errors="replace", timeout=60)
            if proc.returncode:
                problems.append(f"{lib_name}: llvm-readelf rejected the ELF: " +
                                (proc.stderr.strip() or proc.stdout.strip())[:500])
                continue
            elf = proc.stdout
            if lib_name.startswith("lib/arm64-v8a/"):
                if not re.search(r"Class:\s+ELF64", elf) or not re.search(r"Machine:\s+AArch64", elf):
                    problems.append(f"{lib_name}: expected an ELF64 AArch64 binary")
            elif lib_name.startswith("lib/armeabi-v7a/"):
                if not re.search(r"Class:\s+ELF32", elf) or not re.search(r"Machine:\s+ARM", elf):
                    problems.append(f"{lib_name}: expected an ELF32 ARM binary for a 32-bit flavor")
            if not re.search(r"Type:\s+DYN", elf):
                problems.append(f"{lib_name}: expected an Android shared object (DYN)")
            needed = set(re.findall(r"\(NEEDED\).*?\[([^\]]+)\]", elf))
            for dependency in required_deps:
                if dependency not in needed:
                    problems.append(f"{lib_name}: dynamic dependency {dependency} missing")
    return problems


def selftest(version, aapt2, readelf):
    passed = 0
    failures = []

    def check(label, cond):
        nonlocal passed
        if cond:
            passed += 1
        else:
            failures.append(label)

    # --- Synthetic resource-table fixtures (built in memory; no dist / res/8G.xml) ---
    nsc_dump = (
        "    resource 0x7f030000 xml/network_security_config\n"
        "        () (file) res/xml/network_security_config.xml type=XML\n"
    )
    multi_dump = (
        "    resource 0x7f030000 xml/network_security_config\n"
        "        () (file) res/xml/network_security_config.xml type=XML\n"
        "        () (file) res/xml/other.xml type=XML\n"
    )
    other_dump = ("    resource 0x7f030001 other/other\n"
                  "        () (file) res/other.xml type=XML\n")

    nsc_map = parse_resource_file_map(nsc_dump)
    check("synthetic dump: 0x7f030000 -> NSC xml",
          nsc_map.get("7f030000") == {"res/xml/network_security_config.xml"})
    other_map = parse_resource_file_map(other_dump)
    check("synthetic dump: unresolved id absent from map", "7f030000" not in other_map)

    # Parser anchors / type filters: non-XML entries and mid-line mentions are ignored.
    typed_dump = (
        "    resource 0x7f030000 xml/network_security_config\n"
        "        () (file) res/icons/logo.png type=PNG\n"
        "    x resource 0x7f030001 xml/other\n"
    )
    typed_map = parse_resource_file_map(typed_dump)
    check("parser: type=PNG entry ignored", typed_map.get("7f030000") is None)
    check("parser: mid-line resource mention ignored", "7f030001" not in typed_map)

    check("ref @0x7f030000 classified as id", resource_id_from_ref("@0x7f030000") == "7f030000")
    check("legacy name ref classified as name", resource_id_from_ref(NSC_LEGACY_REF) is None)
    check("bare hex ref rejected by id parser", resource_id_from_ref("@7f030000") is None)
    check("partial id rejected by id parser", resource_id_from_ref("@0x7f03000") is None)

    # Synthetic zip fixture: controlled names, built in the system temp dir only.
    with tempfile.TemporaryDirectory(prefix="rincast-selftest-") as tmp:
        synthetic = Path(tmp) / "synthetic.apk"
        with zipfile.ZipFile(synthetic, "w", zipfile.ZIP_DEFLATED) as z:
            z.writestr("AndroidManifest.xml", b"<manifest/>")
            z.writestr("res/xml/network_security_config.xml", b"network-security-config")
            z.writestr("lib/arm64-v8a/librincast.so", b"\x7fELF")
        with zipfile.ZipFile(synthetic) as z:
            names = set(z.namelist())

    entry, problem = resolve_nsc_entry(NSC_LEGACY_REF, names, lambda: nsc_dump)
    check("legacy ref resolves to legacy entry",
          entry == LEGACY_NSC_ENTRY and problem is None)
    entry, problem = resolve_nsc_entry("@0x7f030000", names, lambda: nsc_dump)
    check("id ref resolves through resource table",
          entry == "res/xml/network_security_config.xml" and problem is None)

    # Negative: legacy entry absent from the zip.
    entry, problem = resolve_nsc_entry(NSC_LEGACY_REF, set(), lambda: nsc_dump)
    check("legacy ref missing legacy path", entry is None and LEGACY_NSC_ENTRY in problem)

    # Negative: id maps to a file absent from the zip names.
    entry, problem = resolve_nsc_entry("@0x7f030000", set(), lambda: nsc_dump)
    check("missing mapped file reports missing problem",
          entry is None and problem and "res/xml/network_security_config.xml" in problem and "missing" in problem)

    # Negative: unresolved id in the resource table.
    entry, problem = resolve_nsc_entry("@0x7f030000", names, lambda: other_dump)
    check("unresolved id reports problem", entry is None and "unresolved" in problem)

    # Negative: every mapped entry must be present; only the absent entry is reported.
    entry, problem = resolve_nsc_entry("@0x7f030000", names, lambda: multi_dump)
    check("multi-mapped missing entry reports only absent entry",
          entry is None and problem and "res/xml/other.xml" in problem
          and "res/xml/network_security_config.xml" not in problem)

    # Fail-closed negative mutations: bad references are rejected, not legacy-fallbacked.
    for bad_ref in ("@xml/../evil", "@xml/network_security_config_bogus", "@7f030000",
                    "@0x7f03000G", "@0x7f03000", "network_security_config", ""):
        entry, problem = resolve_nsc_entry(bad_ref, names, lambda: nsc_dump)
        check(f"fail-closed rejects {bad_ref!r}", entry is None and problem and "neither the legacy" in problem)

    # Corrupt / non-zip inputs must collapse to a recorded problem, not a traceback.
    with tempfile.TemporaryDirectory(prefix="rincast-selftest-") as tmp:
        for label, payload in (("non-zip", b"not a zip archive at all"),
                               ("truncated-zip", b"PK\x03\x04\x10\x00")):
            p = Path(tmp) / f"{label}.apk"
            p.write_bytes(payload)
            try:
                inspect_apk(p, version, aapt2, readelf, flavor=None)
                check(f"{label}: inspected without traceback", True)
            except BAD_APK_EXC as exc:
                check(f"{label}: whitelisted exception ({type(exc).__name__})", True)
            except Exception as exc:  # selftest surfaces any unwhitelisted exception type
                failures.append(f"{label}: unwhitelisted {type(exc).__name__}: {exc}")

    total = passed + len(failures)
    for label in failures:
        print("SELFTEST-FAIL:", label)
    print(f"selftest: {passed}/{total} passed")
    return 1 if failures else 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--apk", type=Path, action="append", default=[],
                        help="APK path to inspect (repeatable; defaults to app-standard-debug.apk)")
    parser.add_argument("--flavor", choices=("standard", "quest1", "neo2"), default=None,
                        help="Override strict manifest flavor auto-detection")
    parser.add_argument("--out", type=Path, required=False)
    parser.add_argument("--selftest", action="store_true",
                        help="Run built-in positive/negative probes and exit")
    args = parser.parse_args()
    version = (REPO / "VERSION").read_text(encoding="utf-8").strip()

    sdk = Path(os.environ.get("ANDROID_HOME", r"C:/Android/Sdk"))
    aapt2 = find_tool("aapt2", sdk, "build-tools/*/aapt2.exe")
    readelf = find_tool("llvm-readelf", sdk, "ndk/*/toolchains/llvm/prebuilt/*/bin/llvm-readelf.exe")

    if args.selftest:
        if not aapt2 or not readelf:
            missing = [n for n, t in (("aapt2", aapt2), ("llvm-readelf", readelf)) if not t]
            print("SKIP: required Android SDK tools missing: " + ", ".join(missing))
            return 2
        return selftest(version, aapt2, readelf)

    if args.out is None:
        parser.error("--out is required unless --selftest is used")

    apks = args.apk or [REPO / "headset/app/build/outputs/apk/standard/debug/app-standard-debug.apk"]
    missing_apks = [p for p in apks if not p.exists()]
    if missing_apks:
        message = ", ".join(str(p) for p in missing_apks) + " does not exist (build APKs first)"
        print("SKIP:", message)
        write_result(args.out, "SKIP", apks[0], version, [message], apks=[str(p) for p in apks])
        return 2

    missing = [name for name, tool in (("aapt2", aapt2), ("llvm-readelf", readelf)) if not tool]
    if missing:
        message = "required Android SDK tools missing: " + ", ".join(missing) + f" (ANDROID_HOME={sdk})"
        print("SKIP:", message)
        write_result(args.out, "SKIP", apks[0], version, [message], apks=[str(p) for p in apks])
        return 2

    problems = []
    for apk_path in apks:
        try:
            apk_problems = inspect_apk(apk_path, version, aapt2, readelf, flavor=args.flavor)
        except BAD_APK_EXC as exc:
            apk_problems = [f"APK inspection failed: {exc}"]
        for p in apk_problems:
            problems.append(f"{apk_path.name}: {p}" if len(apks) > 1 else p)
    extra = {"apks": [str(p) for p in apks], "aapt2": aapt2, "llvmReadelf": readelf}
    if args.flavor is not None:
        extra["flavor"] = args.flavor
    write_result(args.out, "FAIL" if problems else "PASS", apks[0], version, problems, **extra)
    for problem in problems:
        print("APK-PROBLEM:", problem)
    if problems:
        return 1
    names = ", ".join(p.name for p in apks)
    print(f"APK integrity ok ({names}, version {version}; AXML + ELF ABI verified)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
