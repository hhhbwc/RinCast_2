#!/usr/bin/env python3
"""Offline APK integrity gate using Android AXML and LLVM ELF readers."""
import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile
from pathlib import Path

REPO = Path(__file__).resolve().parent.parent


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


def inspect_apk(apk_path, version, aapt2, readelf):
    problems = []
    with tempfile.TemporaryDirectory(prefix="rincast-apk-") as tmp, zipfile.ZipFile(apk_path) as apk:
        names = set(apk.namelist())
        lib_name = "lib/arm64-v8a/librincast.so"
        if lib_name not in names:
            problems.append(f"{lib_name} missing")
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
                if manifest is not None and application is None:
                    problems.append("AndroidManifest: application element missing")
                elif application is not None:
                    if application["attrs"].get("allowBackup") != "false":
                        problems.append("AndroidManifest: allowBackup must be false")
                    if "networkSecurityConfig" not in application["attrs"]:
                        problems.append("AndroidManifest: networkSecurityConfig attribute missing")
                    if "res/xml/network_security_config.xml" not in names:
                        problems.append("APK: res/xml/network_security_config.xml missing")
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
                valid_launcher = any(
                    "android.intent.action.MAIN" in {c["attrs"].get("name") for c in f["children"] if c["name"] == "action"}
                    and required_categories <= {c["attrs"].get("name") for c in f["children"] if c["name"] == "category"}
                    for f in launch_filters)
                if main_activity is None:
                    problems.append("AndroidManifest: exported MainActivity missing")
                if not valid_launcher:
                    problems.append("AndroidManifest: one MAIN intent-filter must include LAUNCHER, Quest, HTC and OpenXR categories")
        if lib_name in names:
            native = Path(tmp) / "librincast.so"
            native.write_bytes(apk.read(lib_name))
            proc = subprocess.run([readelf, "-h", "-d", str(native)], capture_output=True,
                                  encoding="utf-8", errors="replace", timeout=60)
            if proc.returncode:
                problems.append("librincast.so: llvm-readelf rejected the ELF: " +
                                (proc.stderr.strip() or proc.stdout.strip())[:500])
            else:
                elf = proc.stdout
                if not re.search(r"Class:\s+ELF64", elf) or not re.search(r"Machine:\s+AArch64", elf):
                    problems.append("librincast.so: expected an ELF64 AArch64 binary")
                if not re.search(r"Type:\s+DYN", elf):
                    problems.append("librincast.so: expected an Android shared object (DYN)")
                needed = set(re.findall(r"\(NEEDED\).*?\[([^\]]+)\]", elf))
                for dependency in ("liblog.so", "libandroid.so", "libEGL.so", "libGLESv3.so", "libmediandk.so"):
                    if dependency not in needed:
                        problems.append(f"librincast.so: dynamic dependency {dependency} missing")
    return problems


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--apk", type=Path,
                        default=REPO / "headset/app/build/outputs/apk/standard/debug/app-standard-debug.apk")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    version = (REPO / "VERSION").read_text(encoding="utf-8").strip()
    if not args.apk.exists():
        message = f"{args.apk} does not exist (build it first: assembleStandardDebug)"
        print("APK-SKIP:", message)
        write_result(args.out, "SKIP", args.apk, version, [message])
        return 2

    sdk = Path(os.environ.get("ANDROID_HOME", r"C:/Android/Sdk"))
    aapt2 = find_tool("aapt2", sdk, "build-tools/*/aapt2.exe")
    readelf = find_tool("llvm-readelf", sdk, "ndk/*/toolchains/llvm/prebuilt/*/bin/llvm-readelf.exe")
    missing = [name for name, tool in (("aapt2", aapt2), ("llvm-readelf", readelf)) if not tool]
    if missing:
        message = "required Android SDK tools missing: " + ", ".join(missing) + f" (ANDROID_HOME={sdk})"
        print("APK-SKIP:", message)
        write_result(args.out, "SKIP", args.apk, version, [message])
        return 2

    try:
        problems = inspect_apk(args.apk, version, aapt2, readelf)
    except (OSError, zipfile.BadZipFile, KeyError, subprocess.SubprocessError) as exc:
        problems = [f"APK inspection failed: {exc}"]
    write_result(args.out, "FAIL" if problems else "PASS", args.apk, version, problems,
                 aapt2=aapt2, llvmReadelf=readelf)
    for problem in problems:
        print("APK-PROBLEM:", problem)
    if problems:
        return 1
    print(f"APK integrity ok ({args.apk.name}, version {version}; AXML + ELF64 AArch64 verified)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
