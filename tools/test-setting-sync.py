"""Compile production settings methods with CPU-only stream/store stubs; never contacts a device."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import subprocess
import sys

sys.stdout.reconfigure(encoding="utf-8", errors="replace")

_LOCAL_INCLUDE_RE = re.compile(r'^\s*#\s*include\s*"([^"]+)"', re.MULTILINE)


def _hash_harness_inputs(cpp_files, include_dirs, cl_cmd):
    h = hashlib.sha256()
    for part in cl_cmd:
        h.update(str(part).encode("utf-8"))
        h.update(b"\0")
    visited = set()
    queue = []
    for cpp_path in cpp_files:
        p = Path(cpp_path).resolve()
        data = p.read_bytes()
        h.update(b"SRC:")
        h.update(p.name.encode("utf-8"))
        h.update(b"\0")
        h.update(data)
        h.update(b"\0")
        queue.append((p.parent, data.decode("utf-8", errors="ignore")))
    while queue:
        cur_dir, text = queue.pop()
        for inc in _LOCAL_INCLUDE_RE.findall(text):
            for cand in [cur_dir / inc] + [Path(d) / inc for d in include_dirs]:
                if cand.is_file():
                    resolved = cand.resolve()
                    if resolved not in visited:
                        visited.add(resolved)
                        data = resolved.read_bytes()
                        h.update(b"INC:")
                        h.update(str(resolved).encode("utf-8"))
                        h.update(b"\0")
                        h.update(data)
                        h.update(b"\0")
                        queue.append((resolved.parent, data.decode("utf-8", errors="ignore")))
                    break
    return h.hexdigest()


def _compile_cached_harness(cl_cmd, cpp_files, include_dirs, exe, build_log, cwd, env):
    hash_file = exe.with_suffix(".sha256")
    expected = _hash_harness_inputs(cpp_files, include_dirs, cl_cmd)
    cached_hash = None
    if exe.is_file() and exe.stat().st_size > 0 and hash_file.is_file():
        try:
            cached_hash = hash_file.read_text(encoding="utf-8").strip()
        except (OSError, UnicodeDecodeError):
            cached_hash = None
    if cached_hash == expected and len(expected) == 64:
        return 0
    try:
        hash_file.unlink(missing_ok=True)
    except OSError:
        pass
    built = subprocess.run(cl_cmd, cwd=cwd, env=env, capture_output=True)
    build_log.write_bytes(built.stdout + built.stderr)
    if built.returncode:
        print((built.stdout + built.stderr).decode("utf-8", errors="replace"))
        return built.returncode
    if exe.is_file() and exe.stat().st_size > 0:
        hash_file.write_text(expected + "\n", encoding="utf-8")
    return 0


def _hard_fail(rc):
    # run-offline-gates.py maps exit code 2 to "SKIP" (its lines 110-114). cl.exe exits with
    # exactly 2 on a compile error, so every raw `return rc` below was a channel that demoted
    # a broken harness into a silently-skipped gate — the root cause that let the R32 stub
    # drift (m_closeDone / RetirePool / VrOf) go unnoticed. Any nonzero harness result here is
    # a hard failure; collapse it to 1. Intentional SKIP signalling must stay an explicit
    # `return 2` in this script, never a forwarded tool exit code.
    return 1 if rc else 0

REPO = Path(__file__).resolve().parents[1]
CPP = (REPO / "pc/streamer/src/session/client_session.cpp").read_text(encoding="utf-8")
HEADER = (REPO / "pc/streamer/src/session/client_session.h").read_text(encoding="utf-8")
VIDEO_SENDER_HEADER = (REPO / "pc/streamer/src/stream/video_sender.h").read_text(encoding="utf-8")
SETTINGS_HEADER = (REPO / "pc/streamer/src/settings.h").read_text(encoding="utf-8")
SETTINGS_CPP = (REPO / "pc/streamer/src/settings.cpp").read_text(encoding="utf-8")
HEADSET_CPP = (REPO / "headset/app/src/main/cpp/app/app.cpp").read_text(encoding="utf-8")

SOURCE_NAMES = {
    id(CPP): "pc/streamer/src/session/client_session.cpp",
    id(HEADER): "pc/streamer/src/session/client_session.h",
    id(VIDEO_SENDER_HEADER): "pc/streamer/src/stream/video_sender.h",
    id(SETTINGS_HEADER): "pc/streamer/src/settings.h",
    id(SETTINGS_CPP): "pc/streamer/src/settings.cpp",
    id(HEADSET_CPP): "headset/app/src/main/cpp/app/app.cpp",
}
_CPP_TOKENS = re.compile(r'"(?:\\.|[^"\\])*"|(?<![\w])\'(?:\\.|[^\'\\])*\'|//[^\n]*|/\*[\s\S]*?\*/|[{}]')
_CPP_KEYWORDS = {
    "alignas", "alignof", "auto", "bool", "break", "case", "catch", "char", "class",
    "const", "constexpr", "consteval", "constinit", "continue", "decltype", "default",
    "delete", "do", "double", "else", "enum", "explicit", "extern", "false", "final",
    "float", "for", "friend", "goto", "if", "inline", "int", "long", "mutable",
    "namespace", "new", "noexcept", "nullptr", "operator", "override", "private",
    "protected", "public", "return", "short", "signed", "sizeof", "static",
    "static_assert", "struct", "switch", "template", "this", "throw", "true", "try",
    "typedef", "typename", "union", "unsigned", "using", "virtual", "void", "volatile",
    "while",
}


def block(source, signature, filename=None):
    file_label = filename or SOURCE_NAMES.get(id(source), "<unknown>")
    matches = source.count(signature)
    if matches == 0:
        raise AssertionError(
            f"[block extract FAILED] file={file_label} signature={signature!r} matches=0. "
            f"Function or block may have moved/renamed; locate it with: git grep -n {signature!r}"
        )
    if matches > 1:
        print(
            f"[block extract WARNING] file={file_label} signature={signature!r} matches={matches} "
            f"(using first match); verify with: git grep -n {signature!r}",
            file=sys.stderr,
        )
    start = source.index(signature)
    try:
        opening = source.index("{", start)
    except ValueError as exc:
        raise AssertionError(
            f"[block extract FAILED] file={file_label} signature={signature!r} has no opening '{{'"
        ) from exc
    depth = 0
    for match in _CPP_TOKENS.finditer(source, opening):
        if match[0] == "{":
            depth += 1
        elif match[0] == "}":
            depth -= 1
            if depth == 0:
                return source[start:match.end()]
    raise AssertionError(f"[block extract FAILED] file={file_label} unclosed block for signature={signature!r}")


def _mask_cpp(text):
    chars = list(text)
    for match in _CPP_TOKENS.finditer(text):
        if match[0] in ("{", "}"):
            continue
        for idx in range(match.start(), match.end()):
            if text[idx] not in "\r\n":
                chars[idx] = " "
    return "".join(chars)


def _extract_type_body(masked, type_name):
    pattern = re.compile(rf"\b(struct|class)\s+{re.escape(type_name)}\b([^;{{}}]*)\{{")
    match = pattern.search(masked)
    if not match:
        return None, None
    kind = match.group(1)
    open_pos = match.end() - 1
    depth = 0
    for pos in range(open_pos, len(masked)):
        ch = masked[pos]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return kind, masked[open_pos + 1:pos]
    return None, None


def _extract_public_members(text, type_name):
    masked = _mask_cpp(text)
    kind, body = _extract_type_body(masked, type_name)
    if body is None:
        return None
    members = set()
    access = "public" if kind == "struct" else "private"
    depth = 0
    stmt = []
    for ch in body:
        if ch == "{":
            if depth == 0:
                stmt.append(" { ")
            depth += 1
            continue
        if ch == "}":
            depth -= 1
            if depth == 0:
                stmt.append(" } ")
            continue
        if depth > 0:
            continue
        if ch in ";\n":
            chunk = "".join(stmt).strip()
            stmt.clear()
            if not chunk:
                continue
            label = re.match(r"^(public|private|protected)\s*:\s*(.*)$", chunk)
            if label:
                access = label.group(1)
                chunk = label.group(2).strip()
                if not chunk:
                    continue
            if access != "public":
                continue
            if re.match(r"^(using|typedef|friend|enum|struct|class|static_assert|#)\b", chunk):
                continue
            method = re.search(r"(~?\b[A-Za-z_]\w*)\s*\(", chunk)
            if method and "=" not in chunk[:method.start()]:
                name = method.group(1)
                if not name.startswith("~") and name != type_name and name not in _CPP_KEYWORDS:
                    members.add(name)
                continue
            for name in _declarator_names(chunk):
                if name != type_name and name not in _CPP_KEYWORDS:
                    members.add(name)
        else:
            stmt.append(ch)
    return members


def _split_top_level(text):
    parts = []
    depth_angle = depth_paren = depth_bracket = depth_brace = 0
    start = 0
    for pos, ch in enumerate(text):
        if ch == "<":
            depth_angle += 1
        elif ch == ">":
            depth_angle = max(0, depth_angle - 1)
        elif ch == "(":
            depth_paren += 1
        elif ch == ")":
            depth_paren = max(0, depth_paren - 1)
        elif ch == "[":
            depth_bracket += 1
        elif ch == "]":
            depth_bracket = max(0, depth_bracket - 1)
        elif ch == "{":
            depth_brace += 1
        elif ch == "}":
            depth_brace = max(0, depth_brace - 1)
        elif (ch == "," and depth_angle == depth_paren == depth_bracket == depth_brace == 0):
            parts.append(text[start:pos])
            start = pos + 1
    parts.append(text[start:])
    return parts


def _strip_initializers(part):
    depth_angle = depth_paren = depth_bracket = depth_brace = 0
    for pos, ch in enumerate(part):
        if ch == "<":
            depth_angle += 1
        elif ch == ">":
            depth_angle = max(0, depth_angle - 1)
        elif ch == "(":
            depth_paren += 1
        elif ch == ")":
            depth_paren = max(0, depth_paren - 1)
        elif ch == "[":
            depth_bracket += 1
        elif ch == "]":
            depth_bracket = max(0, depth_bracket - 1)
        elif ch == "{":
            depth_brace += 1
        elif ch == "}":
            depth_brace = max(0, depth_brace - 1)
        elif depth_angle == depth_paren == depth_bracket == depth_brace == 0 and ch in "={":
            return part[:pos]
    return part


def _declarator_names(chunk):
    # "bool a=false, b=true;" -> ["a", "b"]. Stub structs pack several
    # declarators per line, so cutting at the first "=" drops all but the first.
    kept = []
    for part in _split_top_level(chunk):
        decl = _strip_initializers(part)
        if not decl or "(" in decl:
            continue
        field = re.search(r"([A-Za-z_]\w*)\s*(?:\[[^\]]*\])?\s*$", decl)
        if field:
            kept.append(field.group(1))
    return kept


def _stub_receivers(masked, stub_name):
    receivers = set()
    for match in re.finditer(
        rf"\b{re.escape(stub_name)}\b\s*(?:[*&]|const\b|volatile\b|\s)*([A-Za-z_]\w*)", masked
    ):
        name = match.group(1)
        if name != stub_name and name not in _CPP_KEYWORDS and name != "operator":
            receivers.add(name)
    for match in re.finditer(
        rf"\b(?:unique_ptr|shared_ptr|optional)\s*<\s*{re.escape(stub_name)}\s*>\s*([A-Za-z_]\w*)",
        masked,
    ):
        receivers.add(match.group(1))
    return receivers


def _check_r3_stub_sync(r3_prelude, r3_body):
    specs = [
        (REPO / "headset/app/src/main/cpp/app/settings.h", "HeadsetSettings", ("HeadsetSettings",)),
        (REPO / "headset/app/src/main/cpp/media/audio.h", "MicCapture", ("FakeMic", "FakeMicCapture", "MicCapture")),
        (REPO / "headset/app/src/main/cpp/media/audio.h", "AudioPlayer", ("FakeAudioPlayer", "FakeAudio", "AudioPlayer")),
    ]
    masked = _mask_cpp(r3_prelude + "\n" + r3_body)
    missing_report = []
    total_missing = 0
    checked = 0
    for header_path, prod_type, stub_candidates in specs:
        stub_name = None
        stub_members = None
        for cand in stub_candidates:
            found = _extract_public_members(r3_prelude, cand)
            if found is not None:
                stub_name = cand
                stub_members = found
                break
        if stub_members is None:
            print(f"[r3-stub-sync] WARNING: stub type for {prod_type} not found in R3_PRELUDE; "
                  f"this member cannot be verified")
            continue
        checked += 1
        receivers = _stub_receivers(masked, stub_name)
        accessed = set()
        for receiver in receivers:
            accessed.update(re.findall(
                rf"\b{re.escape(receiver)}\s*(?:\.|->)\s*([A-Za-z_]\w*)", masked))
        if not header_path.is_file():
            print(f"[r3-stub-sync] WARNING: {header_path} missing; {prod_type} cannot be verified")
            continue
        prod = _extract_public_members(header_path.read_text(encoding="utf-8"), prod_type)
        if prod is None:
            print(f"[r3-stub-sync] WARNING: production {prod_type} not parsed; check degraded")
            continue
        unknown = sorted(n for n in (accessed - stub_members) & prod if n not in _CPP_KEYWORDS)
        if not unknown:
            continue
        total_missing += len(unknown)
        missing_report.append(
            f"{prod_type}->{stub_name}: {', '.join(unknown)} [stub-typed receivers: "
            f"{', '.join(sorted(receivers))}]")
    if checked == 0:
        print("FAIL [r3-stub-sync]: no R3_PRELUDE stub type could be parsed; check is not running")
        return False
    if total_missing:
        print(
            f"FAIL [r3-stub-sync]: R3_PRELUDE stub missing {total_missing} referenced member(s) "
            f"(checked before cl.exe): {'; '.join(missing_report)}"
        )
        return False
    return True


# ---------------------------------------------------------------------------
# R32 P2-5 follow-up: automatic ClientSession stub <-> real-header alignment.
#
# Compares, by name and literal default, the m_-prefixed data members of the real
# `class ClientSession` (pc/streamer/src/session/client_session.h) against the harness
# stub in CLASS, and additionally asserts that every real member the *extracted
# production blocks* reference is present in the stub. That is the exact shape of the
# two forks this round hit: m_closeDone silently defaulted to `true` where the header
# says `false`, and newly extracted WorkerLoop/RestartVideoForProfile references
# (RetirePool/weak_from_this/VrOf) only surfaced as cl.exe exit 2, which the
# orchestrator reads as SKIP.
#
# Deliberate false-positive surface (documented per the review ask):
#   * name-only identity: a stub field may reuse a real name with a stub type
#     (m_vr: shared_ptr<FakeVr> vs shared_ptr<VrStream>) — required by the CPU-only
#     harness, not flagged.
#   * only plain-literal initializers are compared (`= false`, `= 0`). Brace-inits
#     ({false}), constructor-call inits, and absent inits count as "unknown" on that
#     side and are skipped — catching e.g. a real `= true` vs stub `{true}` fork
#     would need full C++ parsing, deliberately out of scope.
#   * methods/constructors are excluded by the top-level-'(' rule; base classes,
#     access specifiers, and static members are not compared at all
#     (enable_shared_from_this / weak_from_this are invisible here by design).
#   * m_-names owned by *other* production classes inside extracted code (e.g. a
#     DesktopStream field) are not in the real ClientSession field set, so the
#     containment rule ignores them — the rule is `accessed ∩ real ⊆ stub`, never
#     `accessed ⊆ stub`.
#   * multi-line declarations are tolerated: the chunk's trailing identifier wins.
def _member_defaults(text, type_name):
    masked = _mask_cpp(text)
    kind, body = _extract_type_body(masked, type_name)
    if body is None:
        return None
    fields = {}
    depth = 0
    stmt = []

    def consume(chunk):
        chunk = chunk.strip()
        if not chunk:
            return
        if re.match(r"^(using|typedef|friend|enum|static_assert|#)\b", chunk):
            return
        # A method is a top-level '(' appearing *before* any top-level '=': initializers such
        # as `json m_clientStats=json::object();` or `= std::make_unique<FakeConnection>()`
        # have call parens, but only right of the '=', and must not be mistaken for methods.
        angle = bracket = 0
        is_method = False
        for ch in chunk:
            if ch == "<":
                angle += 1
            elif ch == ">":
                angle = max(0, angle - 1)
            elif ch == "[":
                bracket += 1
            elif ch == "]":
                bracket = max(0, bracket - 1)
            elif ch == "(" and angle == 0 and bracket == 0:
                is_method = True
                break
            elif ch == "=" and angle == 0 and bracket == 0:
                break
        if is_method:
            return
        for seg in _split_top_level(chunk):
            seg = seg.strip().rstrip(";").strip()
            if not seg:
                continue
            head = _strip_initializers(seg)
            literal = None
            if len(head) < len(seg) and seg[len(head)] == "=":
                raw = seg[len(head) + 1:].strip().rstrip(";").strip()
                if re.fullmatch(r"[A-Za-z_][A-Za-z0-9_.]*|-?\d[\d']*u{0,2}L{0,2}", raw):
                    literal = raw
            name = re.search(r"([A-Za-z_]\w*)\s*$", head)
            if not name:
                continue
            nm = name.group(1)
            if nm.startswith("m_") and nm not in _CPP_KEYWORDS:
                fields[nm] = literal

    for ch in body:
        if ch == "{":
            if depth == 0:
                stmt.append(" ; ")  # inline body starts: terminate the pending declarator
            depth += 1
            continue
        if ch == "}":
            depth -= 1
            continue
        if depth > 0:
            continue
        if ch in ";\n":
            consume("".join(stmt))
            stmt.clear()
        else:
            stmt.append(ch)
    return fields


def _check_client_session_stub_sync(class_text, extracted_production):
    real = _member_defaults(HEADER, "ClientSession")
    stub = _member_defaults(class_text, "ClientSession")
    if real is None or stub is None:
        print("FAIL [session-stub-sync]: ClientSession unparseable "
              f"(real={'ok' if real is not None else 'MISSING'}, "
              f"stub={'ok' if stub is not None else 'MISSING'}); check is not running")
        return False
    # Parser self-test: an injected m_closeDone default flip must be visible. Without this
    # the checker could go vacuous the same way the needle gates did.
    probe = _member_defaults(class_text.replace("bool m_closeDone=false;",
                                                "bool m_closeDone=true;", 1),
                             "ClientSession")
    if probe is None or probe.get("m_closeDone") == stub.get("m_closeDone"):
        print("FAIL [session-stub-sync]: self-test rejected — parser cannot see an injected "
              "literal default change; the drift check would be vacuous")
        return False
    masked = _mask_cpp(extracted_production)
    accessed = set(re.findall(r"\bm_[A-Za-z0-9_]+\b", masked))
    missing = sorted((accessed & set(real)) - set(stub))
    drifted = sorted(n for n in set(real) & set(stub)
                     if real[n] is not None and stub[n] is not None and real[n] != stub[n])
    if missing or drifted:
        if missing:
            print(f"FAIL [session-stub-sync]: extracted production references real ClientSession "
                  f"member(s) the harness stub lacks: {', '.join(missing)}")
        if drifted:
            print(f"FAIL [session-stub-sync]: harness stub literal defaults diverge from "
                  f"client_session.h: " + "; ".join(f"{n} stub={stub[n]} real={real[n]}" for n in drifted))
        return False
    scaffold = sorted(set(stub) - set(real))
    if scaffold:
        print(f"[session-stub-sync] note: {len(scaffold)} stub-only m_* field(s) (test scaffolding, "
              f"not in the real header): {', '.join(scaffold)}")
    print(f"[session-stub-sync] OK: {len(accessed & set(real))} referenced real member(s) all "
          f"present in the stub; {len(set(real) & set(stub))} shared fields, no literal-default drift "
          f"(real class has {len(real)} m_* members)")
    return True


PRELUDE = r'''
#include <nlohmann/json.hpp>
#include "json_field.h"
#include "rc/auto_tune.h"
#include "rc/device_tune.h"
#include "rc/settings_bounds.h"
#include "rc/stream_governor.h"
#include "rc/stream_profile.h"
#include "encode/encode_time_budget.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <functional>
#include <future>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <cstdlib>
#include <vector>
using json = nlohmann::json;
using namespace rcs;
using namespace std::chrono_literals;
#ifndef RC_LOGI
#define RC_LOGI(...) ((void)0)
#endif
#ifndef RC_LOGW
#define RC_LOGW(...) ((void)0)
#endif
int errors=0;
void StartDeadlockWatchdog() {
    std::thread([] {
        std::this_thread::sleep_for(10s);
        std::fputs("FAIL: production-method harness deadlock watchdog expired\n", stderr);
        std::fflush(stderr);
        std::_Exit(70);
    }).detach();
}
namespace rc {
constexpr int kCurrentSettingsSchema=1;
int64_t NowNs() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
void RandomBytes(uint8_t* out, size_t n) { for(size_t i=0;i<n;++i) out[i]=uint8_t(i+1); }
std::string HexEncode(const uint8_t* bytes, size_t n) {
    static constexpr char hex[]="0123456789abcdef";
    std::string out(n*2,'0');
    for(size_t i=0;i<n;++i) { out[i*2]=hex[bytes[i]>>4]; out[i*2+1]=hex[bytes[i]&15]; }
    return out;
}
namespace msg { constexpr auto kUpdateSettings = "settings.update"; constexpr auto kNotice = "notice"; constexpr auto kStats = "stats"; constexpr auto kClientInfo = "client.info"; constexpr auto kStartVr = "vr.start"; constexpr auto kStopVr = "vr.stop"; constexpr auto kStartDesktop = "desktop.start"; constexpr auto kStopDesktop = "desktop.stop"; constexpr auto kLaunchSteamVr = "vr.launchSteamVR"; constexpr auto kStopSteamVr = "vr.stopSteamVR"; constexpr auto kLaunchGame = "games.launch"; constexpr auto kPcKeyboard = "pc.keyboard"; }
namespace synced {
constexpr auto kCodec="codec", kTenBit="tenBit", kAdaptiveBitrate="adaptiveBitrate", kDesktopFps="desktopFps", kStreamProfile="streamProfile";
constexpr const char* kAll[]={kCodec,kTenBit,kAdaptiveBitrate,kDesktopFps,kStreamProfile};
}
inline double EffectiveDecodeBudgetMs(uint32_t maxFpsAtMaxRes, double nominalFps) {
    const double hintBudget = maxFpsAtMaxRes > 0 ? (1000.0 / double(maxFpsAtMaxRes)) * 0.8 : 0.0;
    const double fpsBudget = (std::isfinite(nominalFps) && nominalFps > 1.0) ? std::min(20.0, (1000.0 / nominalFps) * 1.15) : 20.0;
    return hintBudget > 0.0 ? std::min(hintBudget, fpsBudget) : fpsBudget;
}
// Mirrors rc/autoscale.h (r15): the decode budget at the DELIVERED fps; at or above
// slowShare of nominal, or with an unknown rate, it is exactly the nominal budget.
inline double EffectiveDecodeBudgetAtFps(uint32_t maxFpsAtMaxRes, double nominalFps, double measuredFps,
                                         double slowShare = 0.85) {
    const double nominal = EffectiveDecodeBudgetMs(maxFpsAtMaxRes, nominalFps);
    if (!(std::isfinite(measuredFps) && measuredFps > 0.0 && std::isfinite(nominalFps) && nominalFps > 0.0) ||
        measuredFps >= nominalFps * slowShare)
        return nominal;
    return std::max(nominal, EffectiveDecodeBudgetMs(maxFpsAtMaxRes, measuredFps));
}
struct L7Autoscale {
    struct Config { double decodeBudgetMs=20, droppedFps=3; int64_t overNs=0, cooldownNs=0; };
    struct Result { int level=0; bool changed=false; };
    bool forceChange=false;
    int pct=100;
    void Configure(const Config&) {}
    Result Update(double,double,int64_t) { Result r; r.changed=forceChange; if(forceChange) pct=85; return r; }
    int Pct() { return pct; }
};
// Mirrors shared/include/rc/controller_tracking.h:IsControllerProfilePath() used by
// ClientSession::HandleHello for the controllerProfiles handshake field.
inline bool IsControllerProfilePath(std::string_view value) {
    if (value.empty()) return true;
    if (value.size() >= 256 || value.find("/interaction_profiles/") != 0) return false;
    for (unsigned char c : value)
        if (!((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '/' || c == '_' || c == '-' || c == '.')) return false;
    return true;
}
}
// __SESSION_SYNCED_KEYS__
struct ScopedCoInit {};
// __PRODUCTION_SETTINGS__
namespace rcs {
std::filesystem::path DataDir() { return std::filesystem::path(R"(__SETTING_TEST_DIR__)"); }
bool ReadFileBytes(const std::filesystem::path& path, std::vector<uint8_t>& bytes) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    bytes.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    return true;
}
bool g_failSettingsWrite=false;
bool WriteFileAtomic(const std::filesystem::path& path, const std::string& text) {
    if (g_failSettingsWrite) return false;
    std::filesystem::create_directories(path.parent_path());
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
    out.write(text.data(), std::streamsize(text.size()));
    return bool(out);
}
std::string ComputerName() { return "Fixture"; }
// Mirrors pc/streamer/src/settings.cpp:HeadsetName() / DefaultScreenshotDir(), which
// Settings::ToJson and ClientSession::HandleHello call for trusted devices and screenshots.
std::string HeadsetName(const std::string& model) {
    if (model.empty()) return {};
    static const struct { const char* code; const char* name; } kModels[] = {
        {"A8110", "PICO 4"}, {"A9210", "PICO 4 Ultra"}, {"A7H10", "PICO Neo 3"}, {"A7Q10", "PICO G3"},
    };
    for (const auto& m : kModels)
        if (model == m.code) return m.name;
    if (model.rfind("A8", 0) == 0 || model.rfind("A9", 0) == 0 || model.rfind("A7", 0) == 0) return "PICO " + model;
    return model;
}
std::string DefaultScreenshotDir() { return (DataDir() / "RinCast").string(); }
json PcSettingsForLog(const Settings&);
void LogPcSettingsDiff(const json&, const json&) {}
class SettingsStore;
}
namespace rcs {
class SettingsStore {
   public:
    size_t updates=0;
    static SettingsStore& Get();
    Settings Snapshot() const;
    bool Update(const std::function<void(Settings&)>& mutate);
    void Load(bool emitLog = true);
   private:
    bool SaveLocked();
    mutable std::mutex m_mutex;
    Settings m_settings;
};
}
struct HeadsetAckEnvelope {
    std::map<std::string,uint64_t> m_appliedPcRevisions;
    uint64_t m_settingsUpdateRevision=0;
    json StreamSettingsForPc() { return json::object(); }
    json SettingsUpdateForPc();
};
struct App {
    static App& Get() { static App a; return a; }
    int pushUiCalls=0;
    void PushUi(const json&) { ++pushUiCalls; }
    json StateJson() { return {}; }
};
std::string SyncedKeyTitle(const std::string& key) { return key; }
std::string A82RateList(const std::vector<float>& rates) {
    std::string out;
    for (float rate : rates) { if (!out.empty()) out += '/'; out += std::to_string(int(rate + 0.5f)); }
    return out;
}
float EffectiveRefreshRate(float requested, const std::vector<float>& rates) {
    return rates.empty() || std::find(rates.begin(), rates.end(), requested) != rates.end() ? requested : rates.back();
}
struct FakeDesktop {
    struct Info { std::string id="monitor", name="Fixture monitor"; };
    struct Stats { double fps=0, mbps=0; };
    Info Monitor() { return {}; }
    Stats Stats() { return {}; }
};
struct HelloInfo { std::string deviceId="fixture", deviceName="Fixture", model="Model"; };
struct FakeAddress {
    std::string IpString() { return "127.0.0.1"; }
    bool IsLinkLocalV6() { return false; }
};
struct FakeConnection {
    struct Stats { double rttMs=2; };
    FakeAddress Remote() { return {}; }
    Stats Stats() { return {}; }
};
template<class T> std::string CodecName(T) { return "HEVC"; }
// __VIDEO_SENDER_STATS__
struct VrStreamConfig {
    uint32_t foveatedEyeWidth=0, foveatedEyeHeight=0;
    int codec=0, eyeWidth=2000, eyeHeight=2000, fps=72;
};
struct FakeVr {
    struct Config {
        int foveatedEyeWidth=100, foveatedEyeHeight=100;
        int codec=0, eyeWidth=2000, eyeHeight=2000, fps=72;
        operator VrStreamConfig() const {
            return {uint32_t(foveatedEyeWidth),uint32_t(foveatedEyeHeight)};
        }
    };
    Config config;
    VideoSenderStats stats;
    FakeVr() {
        stats.fps=72; stats.encodeMs=4; stats.mbps=20; stats.bitrateKbps=100000;
        stats.clientLatencyMs=40; stats.clientDecodeMs=8; stats.qp=24;
        stats.gameFps=72; stats.encFps=72; stats.droppedFps=0;
        stats.encWidth=2000; stats.encHeight=2000; stats.queueMs=-1;
        stats.lastFrameNs=rc::NowNs(); stats.lastFeedbackNs=rc::NowNs();
    }
    VrStreamConfig Config() { return config; }
    VideoSenderStats Stats() { return stats; }
    bool Running() { return true; }
    void ApplyProfileRung(int) {}
    // AUTO dynamic governor (rc/stream_governor.h): mirrors the real VrStream setters.
    void SetQpFloorOverride(uint32_t) {}
    void SetRateGate(bool) {}
    void SetQueueTargetOverrideMs(double) {}
    bool Paused() { return false; }
};
// R32 gate fix: the extracted WorkerLoop hands its own keep-alive reference to
// rcs::RetirePool (pc/streamer/src/net/teardown_queue.h) instead of deleting on the worker
// stack, so the harness must carry the pool. teardown_queue.h is header-only and std-only,
// but pulling the production header in would drag its net-layer neighbours; this is a
// deliberate semantic mirror (immortal singleton, one detached thread per Post, WaitIdle
// bounded by timeoutMs, Post false only when the thread could not start). If the real
// Post/WaitIdle contract changes, mirror it here; WorkerDoneGuard's "no retire thread"
// branch below is what pins that shape.
namespace rcs {
inline constexpr int kRetireWaitMs = 5000;
class RetirePool {
   public:
    bool Post(std::function<void()> task) {
        if (!task) return true;
        { std::lock_guard lock(m_mutex); ++m_live; }
        try {
            std::thread([this, task = std::move(task)] {
                struct Done { RetirePool* pool; ~Done() { pool->Finish(); } } done{this};
                try { task(); } catch (...) { m_errors.fetch_add(1); }
            }).detach();
            return true;
        } catch (const std::exception&) { Finish(); return false; }
    }
    bool WaitIdle(int timeoutMs) {
        std::unique_lock lock(m_mutex);
        return m_idleCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), [this] { return m_live == 0; });
    }
    size_t Live() const { std::lock_guard lock(m_mutex); return m_live; }
    unsigned Errors() const { return m_errors.load(); }
    static RetirePool& Global() {
        static RetirePool* pool = new RetirePool();
        return *pool;
    }
   private:
    RetirePool() = default;
    void Finish() {
        { std::lock_guard lock(m_mutex); if (m_live) --m_live; }
        m_idleCv.notify_all();
    }
    mutable std::mutex m_mutex;
    std::condition_variable m_idleCv;
    size_t m_live = 0;
    std::atomic<unsigned> m_errors{0};
};
}
'''

CLASS = r'''
// R32 gate fix (REVIEW P2-5 + FIX_R32_TS_THREADS): the stub now mirrors the real
// client_session.h class on every point the extracted production blocks depend on:
//   * std::enable_shared_from_this base (client_session.h:70) — WorkerLoop/Close take their
//     keep-alive through weak_from_this(). C++17 makes weak_from_this() on a non-owned
//     (stack) object return an empty weak_ptr without throwing, so the stack-constructed
//     test sessions exercise exactly the "if (!keepAlive) return;" early-out the real code
//     documents for ~ClientSession.
//   * m_vr is a shared_ptr (real: std::shared_ptr<VrStream>): VrOf() returns a locked copy,
//     which a unique_ptr slot could not hand out.
//   * m_closeDone defaults to false like the real header (line 233) and is flipped by Close
//     under m_lifecycleMutex — the old `= true` fork was dead state that let a future
//     production wait on it pass vacuously in this harness.
struct ClientSession : std::enable_shared_from_this<ClientSession> {
    std::mutex m_syncMutex, m_mutex, m_queueMutex;
    std::condition_variable m_queueCv;
    std::deque<json> m_queue;
    std::thread m_worker;
    std::atomic<bool> m_closed{false};
    std::mutex m_lifecycleMutex;
    std::condition_variable m_lifecycleCv;
    bool m_workerDone=false;
    bool m_closeDone=false;  // mirrors client_session.h:233; Close() flips it (was a silent `= true` fork)
    std::thread::id m_closingThread, m_workerThreadId;  // mirror client_session.h:237-238
    std::atomic<bool> m_replaced{false};  // mirror client_session.h:230
    void MarkReplaced() { m_replaced.store(true, std::memory_order_relaxed); }
    bool Replaced() const { return m_replaced.load(std::memory_order_relaxed); }
    bool m_restartVr=false, m_restartDesktop=false;
    int64_t m_restartDueNs=0, m_lastSettingsRestartNs=0;
    uint64_t m_pcRevision=0;
    std::map<std::string,uint64_t> m_pcKeyRevisions;
    uint64_t m_headsetSettingsUpdateRevision=0;
    std::map<std::string,json> m_ownedSettings;
    std::map<std::string,int64_t> m_ownershipNoticeNs;
    rc::L7Autoscale m_autoscale;
    rc::AutoTune m_autoTune;
    int m_autoProfileEff=-1;
    int64_t m_autoSignalLogNs=0;
    int64_t m_decodeBoundSinceNs=0;
    int64_t m_decodeProfileHoldUntilNs=0;
    std::atomic<int64_t> m_lastExternalGazeNs{0};  // mirrors client_session.h (last valid external gaze)
    std::atomic<bool> m_externalEyeAllowed{false};  // mirrors client_session.h (externalEyeTracking mirror)
    rc::StreamGovernor m_governor;
    uint32_t m_governorAppliedQpFloor=0;
    bool m_governorAppliedRateGate=false;
    double m_governorAppliedQueueMs=0.0;
    std::string m_lastAutoLogKey;
    int64_t m_lastAutoLogNs=0;
    ClientCaps m_caps;
    ClientCaps Caps() const { return m_caps; }
    ClientStreamSettings m_settings;
    std::shared_ptr<FakeVr> m_vr=std::make_shared<FakeVr>();
    // Mirrors client_session.cpp:2399: never read m_vr off the worker thread unlocked —
    // the extracted RestartVideoForProfile/HandleMessage blocks go through this accessor.
    std::shared_ptr<FakeVr> VrOf() { std::lock_guard lock(m_mutex); return m_vr; }
    std::unique_ptr<FakeConnection> m_connection=std::make_unique<FakeConnection>();
    HelloInfo m_hello;
    bool m_remote=false, m_vpn=false, m_slowPath=false;
    std::string m_vrState="idle", m_vrProducer, m_vrApp;
    int64_t m_connectedAtNs=rc::NowNs();
    json m_clientStats=json::object();
    std::map<int,std::unique_ptr<FakeDesktop>> m_desktop;
    std::atomic<int> vrRestarts{0}, desktopRestarts{0}, handled{0}, errors{0}, hmdLogsClosed{0};
    int sentControls=0;
    ClientStreamSettings StreamSettings() { std::lock_guard lock(m_mutex); return m_settings; }
    void RestartVr() { ++vrRestarts; }
    void StopDesktop() {}
    void StartDesktop(const json&) { ++desktopRestarts; }
    void ApplyInputSetting(bool) {}
    void CloseHmdLogs() { ++hmdLogsClosed; }
    void SendServerInfo() {}
    void SendControl(const json&) { ++sentControls; }
    void SendMonitors() {}
    void Enqueue(json);
    void EnqueueLocked(json);
    void ScheduleVideoRestart(bool,bool);
    void WorkerLoop();
    bool ApplyClientInfo(const json&);
    bool AdoptHeadsetOwnedSettingsLocked(const ClientStreamSettings&, const std::map<std::string,json>&);
    bool EnableAutoFoveationLocked();
    void LoadPersistedPcOwnership();
    bool AdoptHeadsetOwnedSettings();
    void OwnSyncedSettings(const json&);
    json SyncedSettingsForUi();
    json OwnedSettingsJson(json* revisions=nullptr);
    json StatusJson();
    void OnSettingsChanged(const json&);
    void OnStreamProfileChanged();
    void RestartVideoForProfile(bool,bool);
    void BaselineRestartVideoForProfile();
    void HandleMessage(const json& m);
    int EffectiveProfileLocked();
    void RunAutoTune(std::unique_lock<std::mutex>&, const Settings&);
    // Mirrors client_session.cpp:365 Start() including the R32 P1-2 ordering fix: m_workerDone
    // is cleared under m_lifecycleMutex *before* the worker spawns (a fresh worker's
    // WorkerDoneGuard could otherwise be "swallowed" by a stale true), and the worker records
    // its own thread id like the production lambda does.
    void Start() {
        std::lock_guard lock(m_lifecycleMutex);
        if (m_closed.load() || m_worker.joinable()) return;
        m_workerDone=false;
        m_worker=std::thread([this]{
            { std::lock_guard inner(m_lifecycleMutex); m_workerThreadId=std::this_thread::get_id(); }
            WorkerLoop();
        });
    }
    // Mirrors the real Close(reason) shape (client_session.cpp:405+): first closer records
    // m_closingThread, moves the worker out to join it (never from inside the worker — that
    // path detaches instead), then flips m_closeDone under m_lifecycleMutex and notifies, so a
    // production `wait_for(..., [this]{ return m_closeDone; })` in extracted blocks has real
    // semantics to bind to here. The queue wakeup still goes under m_queueMutex to avoid the
    // lost-wakeup window the production queue wait has closed.
    void Close(const std::string& reason="test") {
        (void)reason;
        bool first=false;
        std::thread joiner;
        {
            std::lock_guard lock(m_lifecycleMutex);
            first=!m_closed.exchange(true);
            if (first) {
                m_closingThread=std::this_thread::get_id();
                if (m_worker.joinable()) {
                    if (m_worker.get_id()==m_closingThread) m_worker.detach();
                    else joiner=std::move(m_worker);
                }
            }
        }
        { std::lock_guard lock(m_queueMutex); m_closed=true; }
        m_queueCv.notify_all();
        if(joiner.joinable()) joiner.join();
        if (first) {
            { std::lock_guard lock(m_lifecycleMutex); m_closeDone=true; }
            m_lifecycleCv.notify_all();
        }
    }
    ~ClientSession() { Close("destroyed"); }
};
'''

R3_PRELUDE = r'''
#include <nlohmann/json.hpp>
#include "rc/settings_bounds.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>
using json = nlohmann::json;
#define RC_LOGI(...) ((void)0)
#define RC_LOGW(...) ((void)0)
namespace rc { inline int64_t NowNs() { return 100; } namespace msg { constexpr auto kUpdateSettings = "settings.update"; } namespace crypto { inline void Wipe(void*, size_t) {} } }
template <class Fn>
struct ScopeGuard {
    Fn fn;
    ~ScopeGuard() { fn(); }
};
template <class Fn>
ScopeGuard(Fn) -> ScopeGuard<Fn>;
bool g_failHeadsetSave=false;
int g_failHeadsetSaveOnCall=0;
int g_headsetSaveCalls=0;
struct HeadsetSettings {
    std::string codec="auto";
    bool tenBit=false, adaptiveBitrate=true, gazeFoveation=false;
    bool streamAudio=false, micPassthrough=false, micMonitor=false;
    int desktopFps=60;
    int micNoiseSuppression=1;
    float micNoiseStrength=rc::bounds::kMicNoiseStrengthDefault;
    float foveaSize=0, foveaPeriphery=0, volume=1, micVolume=1;
    bool micAutoGain=true;
    bool compatPlainOpenXr=false;
    float refreshRate=72;
    std::string settingsSyncPcId;
    std::string lastPc, lastPcAddress;
    std::map<std::string,uint64_t> appliedPcRevisions, localEditPcRevisions;
    mutable int saveCalls=0;
    bool Save(const std::string&) const {
        ++saveCalls;
        ++g_headsetSaveCalls;
        return !g_failHeadsetSave && saveCalls != g_failHeadsetSaveOnCall;
    }
    json ToJson() const {
        auto j=StreamSettingsJson();
        j["settingsSyncPcId"]=settingsSyncPcId;
        j["lastPc"]=lastPc;
        j["appliedPcRevisions"]=appliedPcRevisions;
        j["localEditPcRevisions"]=localEditPcRevisions;
        return j;
    }
    json StreamSettingsJson() const {
        return {{"codec",codec},{"tenBit",tenBit},{"adaptiveBitrate",adaptiveBitrate},
                {"desktopFps",desktopFps},{"gazeFoveation",gazeFoveation},
                {"foveaSize",foveaSize},{"foveaPeriphery",foveaPeriphery},
                {"streamAudio",streamAudio},{"micPassthrough",micPassthrough},
                {"micNoiseSuppression",micNoiseSuppression},
                {"micNoiseStrength",micNoiseStrength},
                {"micVolume",micVolume},{"micAutoGain",micAutoGain},{"micMonitor",micMonitor}};
    }
};
struct FakeAddress {
    std::string IpString() const { return "127.0.0.1"; }
    std::string ToString() const { return IpString(); }
    bool IsLinkLocalV6() const { return false; }
};
struct DiscoveredPc {
    std::string name,serverId;
    FakeAddress address;
    bool viaVpn=false,viaUsb=false;
};
struct CloudPc { std::string id,name; };
struct ConnectTarget {
    std::string name,cloudSession,connectSecret,sessionToken;
    FakeAddress direct;
    bool viaVpn=false;
    uint64_t usbNetwork=0;
    std::vector<FakeAddress> rendezvous,pcLocalAddrs;
};
struct UsbNetwork { uint64_t handle=7; };
struct FakeDiscovery {
    std::vector<DiscoveredPc> pcs;
    const std::vector<DiscoveredPc>& List() const { return pcs; }
};
struct FakeCloud {
    int connectCalls=0;
    std::vector<std::function<void(bool,ConnectTarget,std::string)>> callbacks;
    void Connect(const std::string&,const std::string&,std::function<void(bool,ConnectTarget,std::string)> cb) {
        ++connectCalls;
        callbacks.push_back(std::move(cb));
    }
};
enum class Mode { Home, Connecting, Desktop, LaunchingVr, Vr };
struct FrameState {};
struct FakeHeadset {};
struct StreamClient {
    enum class State { Connected, Disconnected };
    State state=State::Connected;
    std::vector<json> controls;
    int connectCalls=0;
    int diagnosisCalls=0;
    std::string diagnosis;
    void SetDiagnosis(const std::string& value) { ++diagnosisCalls; diagnosis=value; }
    void Connect(const ConnectTarget&,const json&) { ++connectCalls; }
    State GetState() const { return state; }
    bool IsRemote() const { return false; }
    bool IsVpn() const { return false; }
    void SendControl(const json& m) { controls.push_back(m); }
    void SendAudio(const uint8_t*, size_t) {}
};
struct FakeAudio {
    bool running=false;
    int starts=0, stops=0;
    float volume=0;
    bool pcAudioEnabled=true;
    bool monitorEnabled=false;
    bool Start(bool) { if (!running) ++starts; running=true; return true; }
    void Stop() { if (running) ++stops; running=false; monitorEnabled=false; }
    bool Running() const { return running; }
    void SetVolume(float v) { volume=std::clamp(v,rc::bounds::kSpeakerVolumeMin,rc::bounds::kSpeakerVolumeMax); }
    void SetPcAudioEnabled(bool enabled) { pcAudioEnabled=enabled; }
    void SetMonitorEnabled(bool enabled) { monitorEnabled=enabled; }
    bool MonitorEnabled() const { return monitorEnabled; }
};
struct FakeMic {
    bool running=false;
    int starts=0, stops=0;
    float gain=0;
    int noiseSuppression=1;
    float noiseStrength=rc::bounds::kMicNoiseStrengthDefault;
    FakeAudio* monitorPlayer=nullptr;
    template<class Sink> bool Start(Sink) { if (!running) ++starts; running=true; return true; }
    void Stop() { if (running) ++stops; running=false; monitorPlayer=nullptr; }
    bool Running() const { return running; }
    void SetGain(float v) { gain=std::clamp(v,rc::bounds::kMicVolumeMin,rc::bounds::kMicVolumeMax); }
    bool autoGain=true;
    void SetAutoGain(bool v) { autoGain=v; }
    void SetNoiseStrength(float s) { noiseStrength=std::clamp(s,rc::bounds::kMicNoiseStrengthMin,rc::bounds::kMicNoiseStrengthMax); noiseSuppression=rc::bounds::NoiseStrengthToLegacyLevel(noiseStrength); }
    float NoiseStrength() const { return noiseStrength; }
    void SetNoiseSuppression(int level) { noiseSuppression=std::clamp(level,0,2); noiseStrength=rc::bounds::LegacyNoiseLevelToStrength(noiseSuppression); }
    int NoiseSuppression() const { return noiseSuppression; }
    void SetMonitorPlayer(FakeAudio* p) { monitorPlayer=p; }
};
struct FakeXr {
    int refreshCalls=0;
    float hz=72;
    void SetRefreshRate(float value) { ++refreshCalls; hz=value; }
    float RefreshRate() { return hz; }
};
static FrameState g_lastFrame;
static bool g_haveFrame=false;
// Official HelloJson gained XrInput& and stream settings parameters; this harness
// only needs the shape (an empty hello packet), so accept any production argument list.
template <class... Args>
static json HelloJson(Args&&...) { return json::object(); }
struct VideoDecoder {
    static int compatCalls;
    static bool compatPlain;
    static void SetCompatPlain(bool value) { ++compatCalls; compatPlain=value; }
};
int VideoDecoder::compatCalls=0;
bool VideoDecoder::compatPlain=false;
struct App {
    HeadsetSettings m_settings;
    HeadsetSettings m_lastSavedSettings;
    std::string m_settingsPath="fixture/settings.json";
    json m_loggedSettings=json::object();
    StreamClient m_client;
    FakeAudio m_audio;
    FakeMic m_mic;
    FakeXr m_xr;
    int m_input=0;  // opaque hello-packet argument for the official HelloJson signature
    std::unique_ptr<FakeHeadset> m_headset=std::make_unique<FakeHeadset>();
    UsbNetwork m_usbNetwork;
    FakeDiscovery m_discovery;
    FakeCloud m_cloud;
    std::mutex m_netMutex;
    std::vector<json> m_controlQueue;
    uint64_t m_cloudConnectionGeneration=0;
    bool m_haveLast=false,m_lastIsCloud=false;
    bool m_reconnectAutoConnecting=false;
    DiscoveredPc m_lastLan;
    CloudPc m_lastCloud;
    Mode m_mode=Mode::Home;
    float m_displayHzForPc=0;
    float m_displayOffSince=-1;
    std::string m_runtimeCodecFallback;
    int m_runtimeTenBitFallback = -1;
    std::map<int,int> m_failedTierFloor;
    std::mutex m_decoderMutex;
    std::map<uint8_t,int> m_decoderFailStreak;
    std::map<std::string,uint64_t> m_appliedPcRevisions;
    std::map<std::string,uint64_t> m_localEditPcRevisions;
    std::string m_settingsSyncPcId;
    uint64_t m_settingsUpdateRevision=0;
    json m_lastSyncedSettings=json::object();
    json m_serverInfo=json::object();
    int64_t m_hmdLogNextPumpNs=0;
    bool m_micReleased=false;
    bool SaveSettings();
    bool ApplyPcSettings(const json&, bool persist=true);
    void ApplyStreamSettings();
    bool PrepareSettingsSyncForPc(const std::string&, std::function<bool(HeadsetSettings&)> mutateSettings={});
    bool ApplyServerInfo(const json&);
    void ConnectLan(const DiscoveredPc&);
    void ConnectCloud(const CloudPc&);
    void EnterMode(Mode mode) { m_mode=mode; }
    void RestoreSettingsSyncState();
    void MarkLocalSyncedSettings();
    void ApplyAudioRuntimeFromSettings();
    json StreamSettingsForPc();
    json SettingsUpdateForPc();
};
json App::StreamSettingsForPc() { return m_settings.StreamSettingsJson(); }
'''

R3_TESTS = r'''
void check(bool ok,const char* message) { if(!ok) throw std::runtime_error(message); }
int main() {
    try {
        std::vector<std::string> recheckFailures;
        auto recheck=[&](bool ok,const char* message) { if(!ok) recheckFailures.push_back(message); };
        {
            App saveFailure;
            saveFailure.m_settings.settingsSyncPcId="old-pc";
            saveFailure.m_settings.appliedPcRevisions={{"codec",3}};
            saveFailure.m_settings.localEditPcRevisions={{"codec",4}};
            saveFailure.m_settings.lastPc="old-last-pc";
            saveFailure.m_lastSavedSettings=saveFailure.m_settings;
            const auto before=saveFailure.m_settings;
            saveFailure.m_settingsSyncPcId="new-pc";
            saveFailure.m_appliedPcRevisions={{"codec",8}};
            saveFailure.m_localEditPcRevisions={{"codec",9}};
            saveFailure.m_settings.lastPc="new-last-pc";
            g_failHeadsetSave=true;
            recheck(!saveFailure.SaveSettings() &&
                  saveFailure.m_settings.lastPc==before.lastPc &&
                  saveFailure.m_settings.settingsSyncPcId==before.settingsSyncPcId &&
                  saveFailure.m_settings.appliedPcRevisions==before.appliedPcRevisions &&
                  saveFailure.m_settings.localEditPcRevisions==before.localEditPcRevisions &&
                  saveFailure.m_settingsSyncPcId=="new-pc" &&
                  saveFailure.m_appliedPcRevisions.at("codec")==8 &&
                  saveFailure.m_localEditPcRevisions.at("codec")==9 &&
                  saveFailure.m_lastSavedSettings.lastPc=="old-last-pc",
                  "production SaveSettings did not roll back ordinary settings after write failure");
            g_failHeadsetSave=false;
            check(saveFailure.SaveSettings() && saveFailure.m_lastSavedSettings.settingsSyncPcId=="new-pc" &&
                  saveFailure.m_lastSavedSettings.appliedPcRevisions==saveFailure.m_appliedPcRevisions &&
                  saveFailure.m_lastSavedSettings.localEditPcRevisions==saveFailure.m_localEditPcRevisions,
                  "production SaveSettings could not commit after write recovery");
        }
        {
            App prepareFailure;
            prepareFailure.m_settings.settingsSyncPcId="old-pc";
            prepareFailure.m_settings.appliedPcRevisions={{"codec",3}};
            prepareFailure.m_settings.localEditPcRevisions={{"codec",4}};
            prepareFailure.m_settingsSyncPcId="old-pc";
            prepareFailure.m_appliedPcRevisions={{"codec",3}};
            prepareFailure.m_localEditPcRevisions={{"codec",4}};
            prepareFailure.m_settingsUpdateRevision=41;
            prepareFailure.m_lastSavedSettings=prepareFailure.m_settings;
            g_failHeadsetSave=true;
            recheck(!prepareFailure.PrepareSettingsSyncForPc("new-pc") &&
                  prepareFailure.m_settingsSyncPcId=="old-pc" &&
                  prepareFailure.m_settings.settingsSyncPcId=="old-pc" &&
                  prepareFailure.m_appliedPcRevisions.at("codec")==3 &&
                  prepareFailure.m_localEditPcRevisions.at("codec")==4 &&
                  prepareFailure.m_settingsUpdateRevision==41,
                  "failed PC-switch preparation committed runtime identity, barriers or sequence");
            g_failHeadsetSave=false;
            recheck(prepareFailure.PrepareSettingsSyncForPc("new-pc") &&
                  prepareFailure.m_settingsSyncPcId=="new-pc" &&
                  prepareFailure.m_settings.settingsSyncPcId=="new-pc" &&
                  prepareFailure.m_appliedPcRevisions.empty() &&
                  prepareFailure.m_localEditPcRevisions.empty() &&
                  prepareFailure.SettingsUpdateForPc().at("settingsUpdateRevision").get<uint64_t>()==1,
                  "PC-switch preparation could not retry after write recovery");
        }
        {
            App callbackFailure;
            callbackFailure.m_settings.settingsSyncPcId="old-pc";
            callbackFailure.m_settingsSyncPcId="old-pc";
            callbackFailure.m_settingsUpdateRevision=9;
            callbackFailure.m_appliedPcRevisions={{"codec",4}};
            callbackFailure.m_localEditPcRevisions={{"codec",3}};
            callbackFailure.m_lastSavedSettings=callbackFailure.m_settings;
            g_headsetSaveCalls=0;
            recheck(!callbackFailure.PrepareSettingsSyncForPc("new-pc",[](HeadsetSettings& s) {
                        s.codec="hevc";
                        s.lastPc="partial-pc";
                        return false;
                    }) && callbackFailure.m_settingsSyncPcId=="old-pc" &&
                    callbackFailure.m_settings.settingsSyncPcId=="old-pc" &&
                    callbackFailure.m_settings.codec=="auto" && callbackFailure.m_settings.lastPc.empty() &&
                    callbackFailure.m_appliedPcRevisions==std::map<std::string,uint64_t>({{"codec",4}}) &&
                    callbackFailure.m_localEditPcRevisions==std::map<std::string,uint64_t>({{"codec",3}}) &&
                    callbackFailure.m_settingsUpdateRevision==9 && g_headsetSaveCalls==0,
                  "failed settings mutation callback did not roll back before any save");
        }
        {
            App samePc;
            samePc.m_settings.settingsSyncPcId="same-pc";
            samePc.m_settings.lastPc="old-last-pc";
            samePc.m_settingsSyncPcId="same-pc";
            samePc.m_lastSavedSettings=samePc.m_settings;
            g_headsetSaveCalls=0;
            g_failHeadsetSave=true;
            recheck(!samePc.PrepareSettingsSyncForPc("same-pc",[](HeadsetSettings& s){s.lastPc="new-last-pc";return true;}) &&
                    samePc.m_settings.lastPc=="old-last-pc" && g_headsetSaveCalls==1,
                  "same-PC preparation skipped persistence of connection settings");
            g_failHeadsetSave=false;
            g_headsetSaveCalls=0;
            recheck(samePc.PrepareSettingsSyncForPc("same-pc",[](HeadsetSettings& s){s.lastPc="new-last-pc";return true;}) &&
                    samePc.m_settings.lastPc=="new-last-pc" && g_headsetSaveCalls==1,
                  "same-PC preparation did not commit connection settings in one save");
        }
        {
            App serverInfo;
            serverInfo.m_serverInfo={{"type","old"}};
            serverInfo.m_client.diagnosis="old-diagnosis";
            serverInfo.m_client.diagnosisCalls=1;
            serverInfo.m_hmdLogNextPumpNs=17;
            g_failHeadsetSave=true;
            recheck(!serverInfo.ApplyServerInfo({{"serverId","new-pc"},{"diagnosis","new-diagnosis"},
                                                 {"settings",{{"codec","hevc"}}},
                                                 {"pcRevisions",{{"codec",5}}}}) &&
                    serverInfo.m_serverInfo==json({{"type","old"}}) &&
                    serverInfo.m_client.diagnosis=="old-diagnosis" && serverInfo.m_client.diagnosisCalls==1 &&
                    serverInfo.m_hmdLogNextPumpNs==17 && serverInfo.m_settings.codec=="auto" &&
                    serverInfo.m_appliedPcRevisions.empty() && serverInfo.m_audio.starts==0,
                  "failed server-info save adopted metadata or caused diagnosis/runtime/log-shipping side effects");
            g_failHeadsetSave=false;
            recheck(serverInfo.ApplyServerInfo({{"serverId","new-pc"},{"diagnosis","new-diagnosis"},
                                                {"settings",{{"codec","hevc"},{"streamAudio",true}}},
                                                {"pcRevisions",{{"codec",5},{"streamAudio",5}}}}) &&
                    serverInfo.m_serverInfo.at("diagnosis")=="new-diagnosis" &&
                    serverInfo.m_client.diagnosis=="new-diagnosis" && serverInfo.m_client.diagnosisCalls==2 &&
                    serverInfo.m_hmdLogNextPumpNs>17 && serverInfo.m_settings.codec=="hevc" &&
                    serverInfo.m_audio.running && serverInfo.m_settings.saveCalls==1,
                  "server-info settings could not commit after persistence recovered");
            const int beforeSaves=serverInfo.m_settings.saveCalls;
            recheck(!serverInfo.ApplyServerInfo({{"diagnosis","malformed"},{"settings",{{"codec",17}}}}) &&
                    serverInfo.m_serverInfo.at("diagnosis")=="new-diagnosis" &&
                    serverInfo.m_client.diagnosisCalls==2 && serverInfo.m_settings.saveCalls==beforeSaves,
                  "malformed server-info settings were adopted after validation failure");
        }
        {
            App partialServerInfo;
            partialServerInfo.m_settings.settingsSyncPcId="old-pc";
            partialServerInfo.m_settingsSyncPcId="old-pc";
            partialServerInfo.m_lastSavedSettings=partialServerInfo.m_settings;
            partialServerInfo.m_serverInfo={{"type","old"}};
            partialServerInfo.m_client.diagnosisCalls=1;
            partialServerInfo.m_hmdLogNextPumpNs=17;
            g_headsetSaveCalls=0;
            g_failHeadsetSaveOnCall=2;
            recheck(partialServerInfo.ApplyServerInfo({{"serverId","new-pc"},{"diagnosis","new-diagnosis"},
                                                       {"settings",{{"codec","hevc"}}},
                                                       {"pcRevisions",{{"codec",5}}}}) &&
                    partialServerInfo.m_settingsSyncPcId=="new-pc" &&
                    partialServerInfo.m_settings.settingsSyncPcId=="new-pc" &&
                    partialServerInfo.m_settings.codec=="hevc" &&
                    partialServerInfo.m_serverInfo.at("diagnosis")=="new-diagnosis" &&
                    partialServerInfo.m_client.diagnosisCalls==2 &&
                    partialServerInfo.m_hmdLogNextPumpNs>17 && g_headsetSaveCalls==1,
                  "server-info did not commit PC identity and settings in one atomic save");
            g_failHeadsetSaveOnCall=0;
        }
        {
            App malformedSwitch;
            malformedSwitch.m_settings.settingsSyncPcId="old-pc";
            malformedSwitch.m_settingsSyncPcId="old-pc";
            malformedSwitch.m_lastSavedSettings=malformedSwitch.m_settings;
            malformedSwitch.m_serverInfo={{"type","old"}};
            recheck(!malformedSwitch.ApplyServerInfo({{"serverId","new-pc"},{"settings",{{"codec",17}}}}) &&
                    malformedSwitch.m_settingsSyncPcId=="old-pc" &&
                    malformedSwitch.m_settings.settingsSyncPcId=="old-pc" &&
                    malformedSwitch.m_settings.saveCalls==0 &&
                    malformedSwitch.m_serverInfo==json({{"type","old"}}),
                  "malformed server-info settings committed PC-switch preparation before validation");
            recheck(!malformedSwitch.ApplyServerInfo({{"settings",json::array()}}) &&
                    malformedSwitch.m_serverInfo==json({{"type","old"}}),
                  "non-object server-info settings envelope was accepted");
            recheck(!malformedSwitch.ApplyServerInfo({{"settings",json::object()},{"pcRevisions",json::array()}}) &&
                    malformedSwitch.m_serverInfo==json({{"type","old"}}),
                  "empty server-info settings bypassed malformed revision-envelope validation");
        }
        App app;
        app.ApplyPcSettings({{"settings",{{"streamAudio",true},{"micPassthrough",true}}},
                             {"pcRevisions",{{"streamAudio",4},{"micPassthrough",5}}}});
        check(app.m_audio.running && app.m_mic.running,"PC enable did not start audio and mic runtime");
        check(app.m_audio.starts==1 && app.m_mic.starts==1,"initial runtime start was duplicated");
        check(app.m_client.controls.empty(),"ApplyPcSettings created a settings feedback loop");
        check(app.m_settings.saveCalls==1 && app.m_appliedPcRevisions["streamAudio"]==4 &&
                  app.m_appliedPcRevisions["micPassthrough"]==5,"PC settings/revisions were not saved");
        app.ApplyPcSettings({{"settings",{{"streamAudio",true},{"micPassthrough",true}}}});
        check(app.m_audio.starts==1 && app.m_mic.starts==1,"unchanged runtime settings restarted devices");
        app.ApplyPcSettings({{"settings",{{"streamAudio",false}}},{"pcRevisions",{{"streamAudio",6}}}});
        check(!app.m_audio.running && app.m_mic.running,"partial PC update did not change only audio runtime");
        app.ApplyPcSettings({{"settings",{{"micPassthrough",false}}},{"pcRevisions",{{"micPassthrough",7}}}});
        check(!app.m_mic.running && app.m_audio.stops==1 && app.m_mic.stops==1,"PC disable did not stop runtime");
        app.m_client.state=StreamClient::State::Disconnected;
        app.ApplyPcSettings({{"settings",{{"streamAudio",true},{"micPassthrough",true}}},
                             {"pcRevisions",{{"streamAudio",8},{"micPassthrough",9}}}});
        check(!app.m_audio.running && !app.m_mic.running,"disconnected PC update started runtime");
        app.m_client.state=StreamClient::State::Connected;
        app.m_micReleased=true;
        app.ApplyPcSettings({{"settings",{{"streamAudio",true},{"micPassthrough",true}}},
                             {"pcRevisions",{{"streamAudio",10},{"micPassthrough",10}}}});
        check(app.m_audio.running && !app.m_mic.running,"background microphone release was not respected");
        app.m_micReleased=false;
        app.ApplyPcSettings({{"settings",{{"micPassthrough",true}}},{"pcRevisions",{{"micPassthrough",11}}}});
        check(app.m_mic.running,"foreground PC update did not resume the microphone");
        check(app.m_client.controls.empty(),"runtime reconciliation sent settings back to the PC");
        {
            App failed;
            failed.m_settings.streamAudio=true; failed.m_settings.micPassthrough=true;
            failed.m_audio.running=true; failed.m_mic.running=true;
            failed.m_appliedPcRevisions["codec"]=4;
            failed.m_localEditPcRevisions["codec"]=4;
            failed.m_settings.appliedPcRevisions=failed.m_appliedPcRevisions;
            failed.m_settings.localEditPcRevisions=failed.m_localEditPcRevisions;
            failed.m_lastSavedSettings=failed.m_settings;
            failed.m_lastSyncedSettings=SyncedSettingsSnapshot(failed.m_settings);
            const auto beforeSettings=failed.m_settings.StreamSettingsJson();
            const auto beforeApplied=failed.m_appliedPcRevisions;
            const auto beforeLocal=failed.m_localEditPcRevisions;
            const auto beforeSnapshot=failed.m_lastSyncedSettings;
            g_failHeadsetSave=true;
            recheck(!failed.ApplyPcSettings({{"settings",{{"codec","hevc"},{"streamAudio",false},{"micPassthrough",false}}},
                                            {"pcRevisions",{{"codec",5},{"streamAudio",5},{"micPassthrough",5}}}}) &&
                  failed.m_settings.StreamSettingsJson()==beforeSettings &&
                  failed.m_appliedPcRevisions==beforeApplied && failed.m_localEditPcRevisions==beforeLocal &&
                  failed.m_lastSyncedSettings==beforeSnapshot && failed.m_audio.running && failed.m_mic.running &&
                  failed.m_audio.stops==0 && failed.m_mic.stops==0 && failed.m_client.controls.empty(),
                  "failed headset save retained values, ACK barriers or runtime side effects");
            g_failHeadsetSave=false;
            failed.ApplyPcSettings({{"settings",{{"codec","hevc"},{"streamAudio",false},{"micPassthrough",false}}},
                                    {"pcRevisions",{{"codec",5},{"streamAudio",5},{"micPassthrough",5}}}});
            check(failed.m_settings.codec=="hevc" && !failed.m_settings.streamAudio && !failed.m_settings.micPassthrough &&
                  failed.m_appliedPcRevisions["codec"]==5 && failed.m_localEditPcRevisions.empty() &&
                  !failed.m_audio.running && !failed.m_mic.running,
                  "same PC update could not commit after headset persistence recovered");
        }
        {
            App streamFailure;
            streamFailure.m_settings.codec="h264";
            streamFailure.m_settings.refreshRate=72;
            streamFailure.m_lastSavedSettings=streamFailure.m_settings;
            streamFailure.m_appliedPcRevisions["codec"]=4;
            streamFailure.m_lastSyncedSettings=SyncedSettingsSnapshot(streamFailure.m_settings);
            streamFailure.m_settings.codec="hevc";
            streamFailure.m_settings.refreshRate=90;
            streamFailure.m_settings.compatPlainOpenXr=true;
            streamFailure.m_settings.streamAudio=true;
            streamFailure.m_settings.micPassthrough=true;
            streamFailure.m_displayHzForPc=90;
            streamFailure.m_displayOffSince=5;
            const auto beforeApplied=streamFailure.m_appliedPcRevisions;
            const auto beforeLocal=streamFailure.m_localEditPcRevisions;
            const auto beforeSnapshot=streamFailure.m_lastSyncedSettings;
            VideoDecoder::compatCalls=0;
            g_failHeadsetSave=true;
            streamFailure.ApplyStreamSettings();
            check(streamFailure.m_settings.codec=="h264" && streamFailure.m_settings.refreshRate==72 &&
                  !streamFailure.m_settings.compatPlainOpenXr && !streamFailure.m_settings.streamAudio &&
                  !streamFailure.m_settings.micPassthrough && streamFailure.m_appliedPcRevisions==beforeApplied &&
                  streamFailure.m_localEditPcRevisions==beforeLocal && streamFailure.m_lastSyncedSettings==beforeSnapshot &&
                  VideoDecoder::compatCalls==0 && streamFailure.m_xr.refreshCalls==0 &&
                  !streamFailure.m_audio.running && !streamFailure.m_mic.running &&
                  streamFailure.m_displayHzForPc==90 && streamFailure.m_displayOffSince==5 &&
                  streamFailure.m_client.controls.empty(),
                  "failed ApplyStreamSettings retained values, barriers or runtime side effects");
            g_failHeadsetSave=false;
            streamFailure.m_settings.codec="hevc";
            streamFailure.m_settings.refreshRate=90;
            streamFailure.m_settings.compatPlainOpenXr=true;
            streamFailure.m_settings.streamAudio=true;
            streamFailure.m_settings.micPassthrough=true;
            streamFailure.ApplyStreamSettings();
            check(streamFailure.m_settings.codec=="hevc" && streamFailure.m_settings.refreshRate==90 &&
                  streamFailure.m_settings.compatPlainOpenXr && streamFailure.m_audio.running && streamFailure.m_mic.running &&
                  streamFailure.m_localEditPcRevisions.at("codec")==4 &&
                  streamFailure.m_lastSavedSettings.codec=="hevc" && VideoDecoder::compatCalls==1 &&
                  streamFailure.m_xr.refreshCalls==1 && streamFailure.m_displayHzForPc==0 &&
                  streamFailure.m_displayOffSince==-1 && streamFailure.m_client.controls.size()==1,
                  "ApplyStreamSettings could not commit the same local edit after persistence recovered");
        }
        {
            const int beforeSaves=app.m_settings.saveCalls, beforeStarts=app.m_audio.starts;
            app.ApplyPcSettings({{"settings",{{"streamAudio",false},{"micPassthrough",false},{"codec",17}}}});
            check(app.m_settings.saveCalls==beforeSaves && app.m_audio.starts==beforeStarts && app.m_audio.running && app.m_mic.running,
                  "malformed headset settings partially applied");
        }
        {
            App strict;
            const int beforeSaves=strict.m_settings.saveCalls;
            strict.ApplyPcSettings({{"settings",{{"codec","hevc"},{"desktopFps",90}}},
                                    {"pcRevisions",{{"codec",1},{"futureSetting","bad"}}}});
            check(strict.m_settings.codec=="auto" && strict.m_settings.desktopFps==60 && strict.m_settings.saveCalls==beforeSaves &&
                  strict.m_appliedPcRevisions.empty(),
                  "malformed sibling PC revision partially applied on the headset");
        }
        app.ApplyPcSettings({{"settings",{{"foveaSize",0.005f}}},{"pcRevisions",{{"foveaSize",8}}}});
        check(app.m_settings.foveaSize==0.0f && app.m_appliedPcRevisions["foveaSize"]==8,
              "Auto floor or initial applied revision was lost");
        app.ApplyPcSettings({{"settings",{{"foveaSize",0.35f}}},{"pcRevisions",{{"foveaSize",3}}}});
        check(app.m_appliedPcRevisions["foveaSize"]==8,"applied PC revision moved backward");
        recheck(app.m_settings.foveaSize==0.0f,"delayed PC revision overwrote a newer applied headset value");
        App local;
        local.m_lastSyncedSettings=SyncedSettingsSnapshot(local.m_settings);
        local.ApplyPcSettings({{"settings",{{"codec","hevc"}}},{"pcRevisions",{{"codec",8}}}});
        local.m_settings.codec="av1";
        local.MarkLocalSyncedSettings();
        const auto localUpdate=local.SettingsUpdateForPc();
        check(localUpdate.at("ackPcRevisions").at("codec")==8 &&
              localUpdate.at("settingsUpdateRevision").get<uint64_t>()>0 &&
              !localUpdate.contains("localEditedKeys"),
              "local headset edit did not preserve its ACK and sequenced snapshot envelope");
        local.ApplyPcSettings({{"settings",{{"codec","hevc"}}},{"pcRevisions",{{"codec",8}}}});
        check(local.m_settings.codec=="av1","delayed PC snapshot overwrote a newer local headset edit");
        local.m_appliedPcRevisions.clear();
        local.ApplyPcSettings({{"settings",{{"codec","hevc"}}}});
        check(local.m_settings.codec=="av1",
              "legacy PC snapshot without revisions bypassed the local-edit barrier");
        for(const json& malformed:{json::array(),json(nullptr),json("8")}) {
            local.ApplyPcSettings({{"settings",{{"codec","hevc"}}},{"pcRevisions",malformed}});
            check(local.m_settings.codec=="av1","malformed revision envelope bypassed the local-edit barrier");
        }
        local.ApplyPcSettings({{"settings",{{"codec","h264"}}},{"pcRevisions",{{"codec",9}}}});
        check(local.m_settings.codec=="h264" && local.m_localEditPcRevisions.empty(),
              "newer PC revision did not supersede the local headset edit");
        const auto update=app.SettingsUpdateForPc();
        check(update.at("type")=="settings.update" && update.at("ackPcRevisions").at("foveaSize")==8,
              "production settings.update did not expose top-level ACK");
        check(!update.at("settings").contains("ackPcRevisions"),"production ACK remained nested under settings");
        App sequenceBoundary;
        sequenceBoundary.m_settingsUpdateRevision=UINT64_MAX-1;
        const auto boundaryUpdate=sequenceBoundary.SettingsUpdateForPc();
        recheck(!boundaryUpdate.contains("settingsUpdateRevision") &&
                !sequenceBoundary.SettingsUpdateForPc().contains("settingsUpdateRevision"),
                "headset snapshot exhaustion froze synchronization instead of falling back to legacy delivery");
        sequenceBoundary.PrepareSettingsSyncForPc("new-pc");
        recheck(sequenceBoundary.SettingsUpdateForPc().at("settingsUpdateRevision").get<uint64_t>()==1,
                "switching PCs did not start a fresh snapshot sequence namespace");
        App offlineConflict;
        offlineConflict.m_lastSyncedSettings=SyncedSettingsSnapshot(offlineConflict.m_settings);
        offlineConflict.ApplyPcSettings({{"settings",{{"codec","h264"}}},{"pcRevisions",{{"codec",7}}}});
        offlineConflict.m_settings.codec="av1";
        offlineConflict.MarkLocalSyncedSettings();
        offlineConflict.ApplyPcSettings({{"settings",{{"codec","hevc"}}},{"pcRevisions",{{"codec",8}}}});
        check(offlineConflict.m_settings.codec=="hevc" && offlineConflict.m_localEditPcRevisions.empty(),
              "newer persisted PC revision did not win the documented offline last-write conflict");
        App reconnect;
        reconnect.PrepareSettingsSyncForPc("pc-a");
        reconnect.m_lastSyncedSettings=SyncedSettingsSnapshot(reconnect.m_settings);
        reconnect.ApplyPcSettings({{"settings",{{"codec","h264"}}},{"pcRevisions",{{"codec",12}}}});
        reconnect.m_settings.codec="av1";
        reconnect.MarkLocalSyncedSettings();
        reconnect.PrepareSettingsSyncForPc("pc-a");
        const auto reconnectUpdate=reconnect.SettingsUpdateForPc();
        recheck(reconnectUpdate.at("ackPcRevisions").value("codec",UINT64_MAX)==12,
              "same-PC reconnect discarded the ACK baseline for an offline local edit");
        reconnect.ApplyPcSettings({{"settings",{{"codec","h264"}}},{"pcRevisions",{{"codec",12}}}});
        recheck(reconnect.m_settings.codec=="av1",
              "same-PC reconnect rejected the local edit on the headset but hid its ACK from the PC");
        reconnect.PrepareSettingsSyncForPc("pc-b");
        recheck(reconnect.m_appliedPcRevisions.empty() && reconnect.m_localEditPcRevisions.empty(),
              "switching PCs retained another PC's ACK or local-edit barrier");
        App persistent;
        persistent.PrepareSettingsSyncForPc("pc-persistent");
        persistent.m_lastSyncedSettings=SyncedSettingsSnapshot(persistent.m_settings);
        persistent.ApplyPcSettings({{"settings",{{"codec","h264"}}},{"pcRevisions",{{"codec",10}}}});
        persistent.m_settings.codec="av1";
        persistent.MarkLocalSyncedSettings();
        persistent.SaveSettings();
        App restarted;
        restarted.m_settings=persistent.m_settings;
        restarted.RestoreSettingsSyncState();
        restarted.PrepareSettingsSyncForPc("pc-persistent");
        restarted.ApplyPcSettings({{"settings",{{"codec","h264"}}},{"pcRevisions",{{"codec",10}}}});
        check(restarted.m_settings.codec=="av1" && restarted.m_appliedPcRevisions.at("codec")==10 &&
              restarted.m_localEditPcRevisions.at("codec")==10,
              "headset restart lost persisted ACK/local-edit barriers");
        const auto restartedUpdate=restarted.SettingsUpdateForPc();
        recheck(restartedUpdate.at("ackPcRevisions").at("codec")==10,
              "restarted headset hid its retained ACK from the PC");
        {
            App lan;
            lan.m_settings.settingsSyncPcId="old-pc";
            lan.m_settings.lastPc="old-last-pc";
            lan.m_settingsSyncPcId="old-pc";
            lan.m_haveLast=true;
            lan.m_lastIsCloud=true;
            lan.m_lastLan.serverId="older-pc";
            lan.m_lastSavedSettings=lan.m_settings;
            DiscoveredPc pc;
            pc.name="new-pc"; pc.serverId="new-pc";
            g_headsetSaveCalls=0;
            g_failHeadsetSave=true;
            lan.ConnectLan(pc);
            recheck(lan.m_client.connectCalls==0 && lan.m_mode==Mode::Home &&
                    lan.m_haveLast && lan.m_lastIsCloud && lan.m_lastLan.serverId=="older-pc" &&
                    lan.m_settings.lastPc=="old-last-pc" && lan.m_settingsSyncPcId=="old-pc" &&
                    g_headsetSaveCalls==1,
                    "failed LAN persistence changed retry runtime state or ordinary settings");
            g_failHeadsetSave=false;
            lan.m_settings.saveCalls=0;
            g_headsetSaveCalls=0;
            g_failHeadsetSaveOnCall=2;
            lan.ConnectLan(pc);
            recheck(lan.m_client.connectCalls==1 && lan.m_mode==Mode::Connecting &&
                    !lan.m_lastIsCloud && lan.m_lastLan.serverId=="new-pc" &&
                    lan.m_settings.lastPc=="new-pc" && lan.m_settingsSyncPcId=="new-pc" &&
                    g_headsetSaveCalls==1,
                    "LAN connection did not commit retry state and sync preparation in one save");
            g_failHeadsetSaveOnCall=0;
        }
        {
            App cloud;
            cloud.m_settings.settingsSyncPcId="old-pc";
            cloud.m_settings.lastPc="old-last-pc";
            cloud.m_settingsSyncPcId="old-pc";
            cloud.m_haveLast=true;
            cloud.m_lastIsCloud=false;
            cloud.m_lastCloud.id="older-pc";
            cloud.m_lastSavedSettings=cloud.m_settings;
            CloudPc pc;
            pc.id="new-pc"; pc.name="new-pc";
            g_headsetSaveCalls=0;
            g_failHeadsetSave=true;
            cloud.ConnectCloud(pc);
            recheck(cloud.m_cloud.connectCalls==0 && cloud.m_mode==Mode::Home &&
                    cloud.m_haveLast && !cloud.m_lastIsCloud && cloud.m_lastCloud.id=="older-pc" &&
                    cloud.m_settings.lastPc=="old-last-pc" && cloud.m_settingsSyncPcId=="old-pc" &&
                    g_headsetSaveCalls==1,
                    "failed Cloud persistence changed retry runtime state or ordinary settings");
            g_failHeadsetSave=false;
            cloud.m_settings.saveCalls=0;
            g_headsetSaveCalls=0;
            g_failHeadsetSaveOnCall=2;
            cloud.ConnectCloud(pc);
            recheck(cloud.m_cloud.connectCalls==1 && cloud.m_mode==Mode::Connecting &&
                    cloud.m_lastIsCloud && cloud.m_lastCloud.id=="new-pc" &&
                    cloud.m_settings.lastPc=="new-pc" && cloud.m_settingsSyncPcId=="new-pc" &&
                    g_headsetSaveCalls==1,
                    "Cloud connection did not commit retry state and sync preparation in one save");
            g_failHeadsetSaveOnCall=0;
        }
        {
            App invalidDiagnosis;
            invalidDiagnosis.m_settings.settingsSyncPcId="old-pc";
            invalidDiagnosis.m_settingsSyncPcId="old-pc";
            invalidDiagnosis.m_lastSavedSettings=invalidDiagnosis.m_settings;
            invalidDiagnosis.m_serverInfo={{"type","old"}};
            bool threw=false, accepted=true;
            try {
                accepted=invalidDiagnosis.ApplyServerInfo({{"serverId","new-pc"},{"diagnosis",17},
                                                           {"settings",{{"codec","hevc"}}},
                                                           {"pcRevisions",{{"codec",5}}}});
            } catch(const json::type_error&) { threw=true; }
            recheck(!threw && !accepted && invalidDiagnosis.m_settingsSyncPcId=="old-pc" &&
                    invalidDiagnosis.m_settings.settingsSyncPcId=="old-pc" &&
                    invalidDiagnosis.m_settings.codec=="auto" && invalidDiagnosis.m_serverInfo==json({{"type","old"}}),
                  "malformed diagnosis threw or committed after server-info persistence");
            recheck(!invalidDiagnosis.ApplyServerInfo({{"serverId",nullptr},{"settings",{{"codec","hevc"}}}}) &&
                    invalidDiagnosis.m_settingsSyncPcId=="old-pc" && invalidDiagnosis.m_settings.codec=="auto" &&
                    invalidDiagnosis.m_serverInfo==json({{"type","old"}}),
                  "present malformed serverId was treated as the current PC");
        }
        {
            App reordered;
            reordered.m_lastSavedSettings=reordered.m_settings;
            CloudPc first, second;
            first.id="first-pc"; first.name="first-pc";
            second.id="second-pc"; second.name="second-pc";
            reordered.ConnectCloud(first);
            reordered.ConnectCloud(second);
            recheck(reordered.m_cloud.callbacks.size()==2 && reordered.m_controlQueue.empty(),
                    "cloud reorder fixture did not capture both pending requests");
            ConnectTarget secondTarget;
            secondTarget.name="second-pc";
            reordered.m_cloud.callbacks[1](true,secondTarget,"");
            reordered.m_cloud.callbacks[0](true,secondTarget,"");
            reordered.m_cloud.callbacks[0](false,{},"stale failure");
            recheck(reordered.m_controlQueue.size()==1 &&
                    reordered.m_controlQueue.front().value("serverId",std::string())=="second-pc",
                  "stale cloud completion replaced or disrupted the newer connection request");
        }
        if(!recheckFailures.empty()) {
            for(const auto& failure:recheckFailures) std::fprintf(stderr,"FAIL: %s\n",failure.c_str());
            return 1;
        }
        std::puts(json{{"status","PASS"},{"r3AudioRuntime","PASS"},{"feedbackMessages",app.m_client.controls.size()},
                       {"saves",app.m_settings.saveCalls},{"reviewerAtomicValidation","PASS"},{"reviewerMonotonicAck","PASS"},
                       {"reviewerWholePacketRevisions","PASS"},{"reviewerOfflineLww","PASS"},
                       {"reviewerTopLevelAck","PASS"},{"reviewerLocalEditWins","PASS"},
                       {"reviewerAppliedRevisionWins","PASS"},{"reviewerSnapshotExhaustion","PASS"},
                       {"reviewerMissingRevisionBarrier","PASS"},{"reviewerRestartBarriers","PASS"},
                       {"reviewerStreamPersistenceRollback","PASS"},{"reviewerProductionSaveSettings","PASS"},
                       {"reviewerExhaustionFallback","PASS"},{"reviewerConnectionTransactions","PASS"},
                       {"reviewerServerInfoTransaction","PASS"},{"reviewerServerInfoMetadata","PASS"},
                       {"reviewerCloudReorderedCompletions","PASS"},
                       {"kind","production headset methods; audio/mic/client/network stubbed"}}.dump(2).c_str());
        return 0;
    } catch(const std::exception& e) { std::fprintf(stderr,"FAIL: %s\n",e.what()); return 1; }
}
'''

VR_STREAM_PRELUDE = r'''
#include <nlohmann/json.hpp>
#include "rc/protocol.h"
#include "rc/fovea_placement.h"
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>
using json = nlohmann::json;
int g_logInfos = 0;
int g_logWarnings = 0;
#define RC_LOGI(...) (++g_logInfos)
#define RC_LOGW(...) (++g_logWarnings)

struct VideoFoveation {
    float start[2][2] = {};
    float size = 0.f;
    float density[2] = {};
};

struct VideoDecoder {
    rc::VideoCodec initCodec = rc::VideoCodec::H264;
    int initWidth = 0;
    int initHeight = 0;
    float initFps = 0.f;
    int initCalls = 0;
    int minTier = 0;
    void SetMinTier(int tier) { minTier = tier; }
    std::function<void(double)> sink;
    void SetDecodeSampleSink(std::function<void(double)> cb) { sink = std::move(cb); }
    void Init(rc::VideoCodec codec, int w, int h, float fps) {
        ++initCalls;
        initCodec = codec;
        initWidth = w;
        initHeight = h;
        initFps = fps;
    }
};

struct FakeXr {
    float refreshRate = 90.f;
    float RefreshRate() const { return refreshRate; }
};

struct FakeDecSamples {
    std::vector<float> samples;
    void Push(float v) { samples.push_back(v); }
};

struct FakeStreamClient {
    int resetCalls = 0;
    uint8_t lastResetStream = 255;
    std::vector<double> fedDecodeSamples;
    void ResetStream(uint8_t id) { ++resetCalls; lastResetStream = id; }
    void FeedDecodeSample(double ms) { fedDecodeSamples.push_back(ms); }
};

struct FakeScene {
    int clearExternalCalls = 0;
    int clearKeptCalls = 0;
    void ClearExternal() { ++clearExternalCalls; }
    void ClearKept() { ++clearKeptCalls; }
};

struct FakeIdleTracker {
    int resetCalls = 0;
    void Reset() { ++resetCalls; }
};

struct App {
    int m_vrEyeWidth = 0;
    int m_vrEyeHeight = 0;
    int m_vrCodedEyeWidth = 0;
    int m_vrCodedEyeHeight = 0;
    rc::VideoCodec m_vrCodec = rc::VideoCodec::H264;
    struct LinkPolicy { int dirty = 0; } m_linkPolicy;
    int m_linkPolicyTicks = 0;
    struct GenQuota { int dirty = 0; } m_genQuota;
    bool m_genQuotaAnnounced = false;
    bool m_vrFoveated = false;
    VideoFoveation m_vrFoveation = {};
    FakeXr m_xr;
    FakeDecSamples m_decSamples;
    FakeDecSamples m_decSamples1s;
    FakeStreamClient m_client;
    std::mutex m_decoderMutex;
    std::map<uint8_t, std::shared_ptr<VideoDecoder>> m_decoders;
    std::map<uint8_t, int64_t> m_decoderRetryNs;
    std::map<uint8_t, int> m_decoderFailStreak;
    std::map<int, int> m_failedTierFloor;
    std::set<uint8_t> m_refChainBroken;
    FakeScene m_scene;
    int m_createSwapchainCalls = 0;
    void CreateVrSwapchain() { ++m_createSwapchainCalls; }
    bool m_vrHasFrame = false;
    bool m_vrLatched = false;
    uint32_t m_vrFrameIndex = 0;
    int64_t m_vrLatchNs = 0;
    int64_t m_vrLatchedDisplayNs = 0;
    int m_vrNoPicture = 0;
    FakeIdleTracker m_vrIdleTracker;
    rc::VrFrameMetadata m_vrMeta = {};
    bool m_motionMoves = false;
    bool m_motionConsistent = false;
    int64_t m_motionFrameNs = 0;
    int64_t m_motionIntervalSmoothNs = 0;
    int64_t m_behindSinceNs = 0;
    int64_t m_slipUntilNs = 0;
    int64_t m_slipRetryNs = 0;
    int64_t m_queueKeptUntilNs = 0;
    int64_t m_queuePolicyLogNs = 0;
    std::deque<int64_t> m_slips;
    std::deque<int64_t> m_arrivalSpread;
    int m_queueWanted = 1;
    void ConfigureVrStream(const json& s);
};
'''

VR_STREAM_TESTS = r'''
int main() {
    json results = json::array();
    int failed = 0;
    auto check = [&](const char* name, bool ok) {
        results.push_back({{"name", name}, {"ok", ok}});
        if (!ok) ++failed;
    };

    // 1. Plain VR stream with explicit codedWidth/codedHeight resets stale state and wires sink.
    {
        App app;
        app.m_xr.refreshRate = 90.f;
        app.m_linkPolicy.dirty = 7;
        app.m_linkPolicyTicks = 42;
        app.m_genQuota.dirty = 3;
        app.m_genQuotaAnnounced = true;
        app.m_vrFoveated = true;
        app.m_decoderRetryNs[rc::kVrStreamId] = 999;
        app.m_decoderFailStreak[rc::kVrStreamId] = 4;
        app.m_refChainBroken.insert(rc::kVrStreamId);
        app.m_vrHasFrame = true;
        app.m_vrLatched = true;
        app.m_vrFrameIndex = 123;
        app.m_vrLatchNs = 456;
        app.m_vrLatchedDisplayNs = 789;
        app.m_vrNoPicture = 9;
        app.m_motionMoves = true;
        app.m_motionConsistent = true;
        app.m_motionFrameNs = 111;
        app.m_motionIntervalSmoothNs = 222;
        app.m_behindSinceNs = 1;
        app.m_slipUntilNs = 2;
        app.m_slipRetryNs = 3;
        app.m_queueKeptUntilNs = 4;
        app.m_queuePolicyLogNs = 5;
        app.m_slips.push_back(10);
        app.m_arrivalSpread.push_back(20);
        app.m_queueWanted = 3;

        app.ConfigureVrStream({
            {"eyeWidth", 2176}, {"eyeHeight", 2176},
            {"codedWidth", 1536}, {"codedHeight", 1536},
            {"codec", int(rc::VideoCodec::HEVC)}, {"fps", 90}
        });
        auto dec = app.m_decoders[rc::kVrStreamId];
        bool ok = dec != nullptr &&
            app.m_vrEyeWidth == 2176 && app.m_vrEyeHeight == 2176 &&
            app.m_vrCodec == rc::VideoCodec::HEVC && !app.m_vrFoveated &&
            dec->initCalls == 1 && dec->initCodec == rc::VideoCodec::HEVC &&
            dec->initWidth == 3072 && dec->initHeight == 1536 && dec->initFps == 90.f &&
            app.m_linkPolicy.dirty == 0 && app.m_linkPolicyTicks == 0 &&
            app.m_genQuota.dirty == 0 && !app.m_genQuotaAnnounced &&
            !app.m_decoderRetryNs.count(rc::kVrStreamId) &&
            !app.m_decoderFailStreak.count(rc::kVrStreamId) &&
            !app.m_refChainBroken.count(rc::kVrStreamId) &&
            app.m_scene.clearExternalCalls == 1 && app.m_scene.clearKeptCalls == 1 &&
            app.m_client.resetCalls == 1 && app.m_client.lastResetStream == rc::kVrStreamId &&
            app.m_createSwapchainCalls == 1 && app.m_vrIdleTracker.resetCalls == 1 &&
            !app.m_vrHasFrame && !app.m_vrLatched && app.m_vrFrameIndex == 0 &&
            app.m_vrLatchNs == 0 && app.m_vrLatchedDisplayNs == 0 && app.m_vrNoPicture == 0 &&
            !app.m_motionMoves && !app.m_motionConsistent &&
            app.m_motionFrameNs == 0 && app.m_motionIntervalSmoothNs == 0 &&
            app.m_behindSinceNs == 0 && app.m_slipUntilNs == 0 && app.m_slipRetryNs == 0 &&
            app.m_queueKeptUntilNs == 0 && app.m_queuePolicyLogNs == 0 &&
            app.m_slips.empty() && app.m_arrivalSpread.empty() && app.m_queueWanted == 1;
        if (dec && dec->sink) dec->sink(4.25);
        ok = ok && app.m_decSamples.samples.size() == 1 &&
            std::fabs(app.m_decSamples.samples[0] - 4.25f) < 1e-4f &&
            app.m_client.fedDecodeSamples.size() == 1 &&
            std::fabs(app.m_client.fedDecodeSamples[0] - 4.25) < 1e-6;
        check("vr_plain_coded_size_and_reset", ok);
    }

    // 2. Legacy plain VR stream omitting codedWidth/codedHeight and fps falls back to eye size & XR refresh (or 72).
    {
        App app;
        app.m_xr.refreshRate = 120.f;
        app.ConfigureVrStream({{"eyeWidth", 2048}, {"eyeHeight", 2048}, {"codec", int(rc::VideoCodec::H264)}});
        auto dec1 = app.m_decoders[rc::kVrStreamId];
        bool ok1 = dec1 && dec1->initCodec == rc::VideoCodec::H264 &&
            dec1->initWidth == 4096 && dec1->initHeight == 2048 && dec1->initFps == 120.f;
        app.m_xr.refreshRate = 0.f;
        app.ConfigureVrStream({{"eyeWidth", 1920}, {"eyeHeight", 1920}});
        auto dec2 = app.m_decoders[rc::kVrStreamId];
        bool ok2 = dec2 && dec2->initCodec == rc::VideoCodec::HEVC &&
            dec2->initWidth == 3840 && dec2->initHeight == 1920 && dec2->initFps == 72.f;
        check("vr_legacy_omitted_coded_and_fps_fallback", ok1 && ok2);
    }

    // 3. Valid foveation block takes ownership of coded size and computes snapped start + density.
    {
        App app;
        app.ConfigureVrStream({
            {"eyeWidth", 2688}, {"eyeHeight", 2688},
            {"codec", int(rc::VideoCodec::HEVC)}, {"fps", 72},
            {"codedWidth", "ignored-when-foveated"},
            {"foveation", {{"eyeWidth", 1792}, {"eyeHeight", 1792}, {"size", 0.5}}}
        });
        auto dec = app.m_decoders[rc::kVrStreamId];
        const float expDensity = std::clamp((1792.f / 2688.f - 0.5f) / 0.5f, 1e-3f, 1.f);
        const float expStart = rc::SnapFoveaOriginToEvenPixels(0.25f, 0.5f, expDensity, 2688u);
        bool ok = dec && app.m_vrFoveated &&
            dec->initWidth == 3584 && dec->initHeight == 1792 && dec->initFps == 72.f &&
            std::fabs(app.m_vrFoveation.size - 0.5f) < 1e-5f &&
            std::fabs(app.m_vrFoveation.density[0] - expDensity) < 1e-5f &&
            std::fabs(app.m_vrFoveation.density[1] - expDensity) < 1e-5f &&
            std::fabs(app.m_vrFoveation.start[0][0] - expStart) < 1e-5f &&
            std::fabs(app.m_vrFoveation.start[1][1] - expStart) < 1e-5f;
        check("vr_valid_foveation_layout", ok);
    }

    // 4. Out-of-bounds foveation geometry falls back cleanly to plain coded size.
    {
        App app;
        app.ConfigureVrStream({
            {"eyeWidth", 2048}, {"eyeHeight", 2048},
            {"codedWidth", 1536}, {"codedHeight", 1536},
            {"codec", int(rc::VideoCodec::HEVC)}, {"fps", 80},
            {"foveation", {{"eyeWidth", 3000}, {"eyeHeight", 1792}, {"size", 0.5}}}
        });
        auto dec = app.m_decoders[rc::kVrStreamId];
        bool ok = dec && !app.m_vrFoveated &&
            dec->initWidth == 3072 && dec->initHeight == 1536 && dec->initFps == 80.f;
        check("vr_invalid_foveation_geometry_fallback", ok);
    }

    // 5. Malformed payloads are rejected atomically with ZERO mutation to live VR stream state.
    {
        App app;
        app.ConfigureVrStream({
            {"eyeWidth", 2048}, {"eyeHeight", 2048},
            {"codedWidth", 1536}, {"codedHeight", 1536},
            {"codec", int(rc::VideoCodec::HEVC)}, {"fps", 72}
        });
        app.m_vrHasFrame = true;
        app.m_queueWanted = 3;
        app.m_vrNoPicture = 5;
        auto origDec = app.m_decoders[rc::kVrStreamId];
        const int origSwap = app.m_createSwapchainCalls;
        const int origReset = app.m_client.resetCalls;
        const int origClearExt = app.m_scene.clearExternalCalls;
        const int origClearKept = app.m_scene.clearKeptCalls;
        const int origWarns = g_logWarnings;

        const std::vector<json> badPayloads = {
            json::array(),
            json(42),
            json(nullptr),
            json{{"eyeWidth", 0}, {"eyeHeight", 2048}},
            json{{"eyeWidth", -100}, {"eyeHeight", 2048}},
            json{{"eyeWidth", "2048"}, {"eyeHeight", 2048}},
            json{{"eyeWidth", 2048}, {"eyeHeight", 2048}, {"codec", "hevc"}},
            json{{"eyeWidth", 2048}, {"eyeHeight", 2048}, {"codec", true}},
            json{{"eyeWidth", 2048}, {"eyeHeight", 2048}, {"codec", 1.5}},
            json{{"eyeWidth", 2048}, {"eyeHeight", 2048}, {"fps", "72"}},
            json{{"eyeWidth", 2048}, {"eyeHeight", 2048}, {"fps", false}},
            json{{"eyeWidth", 2048}, {"eyeHeight", 2048}, {"foveation", true}},
            json{{"eyeWidth", 2048}, {"eyeHeight", 2048}, {"foveation", json::array()}},
            json{{"eyeWidth", 2048}, {"eyeHeight", 2048}, {"foveation", {{"eyeWidth", "1792"}, {"eyeHeight", 1792}, {"size", 0.5}}}},
            json{{"eyeWidth", 2048}, {"eyeHeight", 2048}, {"foveation", {{"eyeWidth", 1792}, {"eyeHeight", 1792.5}, {"size", 0.5}}}},
            json{{"eyeWidth", 2048}, {"eyeHeight", 2048}, {"foveation", {{"eyeWidth", 1792}, {"eyeHeight", 1792}, {"size", "0.5"}}}},
            json{{"eyeWidth", 2048}, {"eyeHeight", 2048}, {"codedWidth", "1536"}, {"codedHeight", 1536}},
            json{{"eyeWidth", 2048}, {"eyeHeight", 2048}, {"codedWidth", 1536}, {"codedHeight", true}},
            json{{"eyeWidth", 2048}, {"eyeHeight", 2048}, {"codedWidth", 1536.5}, {"codedHeight", 1536}},
        };
        bool noThrow = true;
        for (const auto& bad : badPayloads) {
            try {
                app.ConfigureVrStream(bad);
            } catch (...) {
                noThrow = false;
            }
        }
        bool unchanged = noThrow &&
            app.m_vrEyeWidth == 2048 && app.m_vrEyeHeight == 2048 &&
            app.m_vrCodec == rc::VideoCodec::HEVC && !app.m_vrFoveated &&
            app.m_vrHasFrame && app.m_queueWanted == 3 && app.m_vrNoPicture == 5 &&
            app.m_decoders[rc::kVrStreamId] == origDec &&
            app.m_createSwapchainCalls == origSwap &&
            app.m_client.resetCalls == origReset &&
            app.m_scene.clearExternalCalls == origClearExt &&
            app.m_scene.clearKeptCalls == origClearKept &&
            g_logWarnings >= origWarns + 13;
        check("vr_malformed_configs_atomic_reject", unchanged);
    }

    std::printf("%s\n", json{{"passed", int(results.size()) - failed}, {"failed", failed}, {"cases", results}}.dump(2).c_str());
    return failed ? 1 : 0;
}
'''

HEADSET_PERSISTENCE_TESTS = r'''
#include "app/settings.h"
#include "rc/platform.h"
#include <fstream>
#include <iostream>
#include <limits>
namespace rc { void Log(LogLevel, const char*, ...) {} }
int main(int argc, char** argv) {
    try {
        if (argc != 2) return 2;
        const std::filesystem::path root = argv[1];
        const std::filesystem::path run = root / "run";
        std::filesystem::remove_all(run);
        std::filesystem::create_directories(run / "roundtrip");
        rv::HeadsetSettings original;
        original.SetVrScale(original.vrScale);
        original.settingsSyncPcId = "pc-real-io";
        original.appliedPcRevisions = {{"codec", 17}, {"streamAudio", 0}};
        original.localEditPcRevisions = {{"codec", 17}, {"micPassthrough", 4}};
        original.codec = "av1";
        original.streamAudio = false;
        const auto path = run / "roundtrip/settings.json";
        if (!original.Save(path.string())) throw std::runtime_error("real settings Save returned false");
        const auto loaded = rv::HeadsetSettings::Load(path.string());
        const auto originalJson = original.ToJson();
        const auto loadedJson = loaded.ToJson();
        if (loaded.settingsSyncPcId != original.settingsSyncPcId ||
            loaded.appliedPcRevisions != original.appliedPcRevisions ||
            loaded.localEditPcRevisions != original.localEditPcRevisions || loaded.codec != "av1" ||
            loaded.streamAudio || loadedJson != originalJson) {
            for (auto it = originalJson.begin(); it != originalJson.end(); ++it)
                if (!loadedJson.contains(it.key()) || loadedJson[it.key()] != it.value())
                    std::cerr << it.key() << ": " << it.value().dump() << " != "
                              << (loadedJson.contains(it.key()) ? loadedJson[it.key()].dump() : "<missing>") << std::endl;
            throw std::runtime_error("real Save/Load changed settings or restart barriers");
        }
        auto malformed = original.ToJson();
        malformed["appliedPcRevisions"]["future"] = std::numeric_limits<uint64_t>::max();
        malformed["appliedPcRevisions"]["negative"] = -1;
        malformed["appliedPcRevisions"]["string"] = "9";
        rv::HeadsetSettings parsed;
        parsed.FromJson(malformed);
        if (parsed.appliedPcRevisions != original.appliedPcRevisions)
            throw std::runtime_error("real FromJson accepted invalid restart revisions");
        const auto blocked = run / "roundtrip/blocked.json";
        std::ofstream(blocked) << "existing-settings";
        std::filesystem::create_directory(blocked.string() + ".tmp");
        if (original.Save(blocked.string())) throw std::runtime_error("real Save ignored open failure");
        std::ifstream existing(blocked);
        const std::string contents((std::istreambuf_iterator<char>(existing)), std::istreambuf_iterator<char>());
        if (contents != "existing-settings") throw std::runtime_error("failed Save replaced existing settings");
        const auto renameBlocked = run / "roundtrip/rename-blocked.json";
        std::filesystem::create_directory(renameBlocked);
        if (original.Save(renameBlocked.string())) throw std::runtime_error("real Save ignored rename failure");
        if (!std::filesystem::is_directory(renameBlocked))
            throw std::runtime_error("failed rename replaced the existing settings target");
        std::cout << R"({"status":"PASS","productionRoundTrip":"PASS","writeFailure":"PASS","renameFailure":"PASS"})" << std::endl;
        return 0;
    } catch (const std::exception& e) {
        std::cerr << "FAIL: " << e.what() << std::endl;
        return 1;
    }
}
'''

TESTS = r'''
void check(bool ok,const char* message) { if(!ok) throw std::runtime_error(message); }
json report(ClientSession& s,json settings) {
    std::lock_guard lock(s.m_mutex);
    json revisions=json::object();
    for(auto key:kSessionSyncedKeys) if(settings.contains(key)) revisions[key]=s.m_pcKeyRevisions[key];
    return {{"type",rc::msg::kUpdateSettings},{"settings",settings},{"_pcRevisions",revisions}};
}
json ackReport(json settings,json acknowledgements,bool legacy=false) {
    HeadsetAckEnvelope headset;
    headset.m_appliedPcRevisions=acknowledgements.get<std::map<std::string,uint64_t>>();
    static uint64_t nextRevision=0;
    headset.m_settingsUpdateRevision=++nextRevision;
    auto message=headset.SettingsUpdateForPc();
    if(legacy) message.erase("settingsUpdateRevision");
    message["settings"]=std::move(settings);
    return message;
}
void setIssuedRevisions(ClientSession& session,json acknowledgements) {
    for(auto it=acknowledgements.begin();it!=acknowledgements.end();++it) {
        const auto revision=it.value().get<uint64_t>();
        session.m_pcKeyRevisions[it.key()]=revision;
        session.m_pcRevision=std::max(session.m_pcRevision,revision);
    }
}
int main() {
StartDeadlockWatchdog();
try {
    std::vector<std::string> recheckFailures;
    auto recheck=[&](bool ok,const char* message) { if(!ok) recheckFailures.push_back(message); };
    ClientSession baseline;
    for(int i=0;i<20;++i) baseline.BaselineRestartVideoForProfile();
    check(baseline.vrRestarts==20,"baseline does not expose 20 restarts");
    {
        ClientSession race;
        race.OwnSyncedSettings({{"codec","hevc"}});
        const auto sentEarly=ackReport({{"codec","av1"}},{{"codec",0}});
        race.OwnSyncedSettings({{"codec","h264"}});
        race.ApplyClientInfo(sentEarly);
        check(race.StreamSettings().codec=="h264","send-early/arrive-late ACK snapshot overwrote newer PC codec");
        check(race.m_ownedSettings.at("codec")==json("h264"),"stale ACK snapshot stole PC codec ownership");
        race.AdoptHeadsetOwnedSettings();
        check(SettingsStore::Get().Snapshot().codec=="h264","stale ACK snapshot rolled back SettingsStore");
        const auto fresh=ackReport({{"codec","av1"}},{{"codec",race.m_pcKeyRevisions["codec"]}});
        race.ApplyClientInfo(fresh);
        check(!race.m_ownedSettings.count("codec"),"fresh ACK did not transfer codec ownership");
    }
    {
        ClientSession local;
        local.OwnSyncedSettings({{"codec","h264"}});
        json delayedLocalEdit=ackReport({{"codec","av1"}},{{"codec",0}});
        delayedLocalEdit["localEditedKeys"]=json::array({"codec"});
        local.ApplyClientInfo(delayedLocalEdit);
        check(local.m_ownedSettings.count("codec") && local.StreamSettings().codec=="h264",
              "delayed local-edit marker overrode a newer PC revision");
        const auto currentRevision=local.m_pcKeyRevisions["codec"];
        local.ApplyClientInfo(ackReport({{"codec","av1"}},{{"codec",currentRevision}}));
        check(!local.m_ownedSettings.count("codec") && local.StreamSettings().codec=="av1",
              "headset edit acknowledging the current PC revision was rejected");
        local.AdoptHeadsetOwnedSettings();
        check(SettingsStore::Get().Snapshot().codec=="av1" &&
              SettingsStore::Get().Snapshot().syncedSettingOwners.at("codec")=="headset",
              "acknowledged headset edit did not transfer persistent ownership");
    }
    {
        ClientSession malformedAck;
        malformedAck.OwnSyncedSettings({{"codec","h264"}});
        for(const json& bad:{json(1.5),json(1e300),json(-1),json(UINT64_MAX),json("8")}) {
            json message=ackReport({{"codec","av1"}},json::object());
            message["ackPcRevisions"]["codec"]=bad;
            malformedAck.ApplyClientInfo(message);
            check(malformedAck.m_ownedSettings.count("codec") && malformedAck.StreamSettings().codec=="h264",
                  "malformed ACK stole PC ownership");
        }
        for(const json& bad:{json::array(),json(nullptr),json("8")}) {
            json message=ackReport({{"codec","av1"}},json::object());
            message["ackPcRevisions"]=bad;
            malformedAck.ApplyClientInfo(message);
            check(malformedAck.m_ownedSettings.count("codec") && malformedAck.StreamSettings().codec=="h264",
                  "malformed ACK envelope bypassed PC ownership");
        }
    }
    {
        ClientSession split;
        setIssuedRevisions(split,{{"codec",2}});
        split.Enqueue(ackReport({{"codec","hevc"}},{{"codec",2}},true));
        split.Enqueue(ackReport({{"codec","av1"}},{{"codec",1}},true));
        check(!split.m_queue.empty(),"valid legacy ACK reports were rejected before coalescing");
        const auto& atomic=split.m_queue.front();
        check(atomic["settings"]["codec"]==json("hevc") && atomic["ackPcRevisions"]["codec"]==json(2),
              "legacy coalescing paired an old value with a newer ACK revision");
    }
    {
        ClientSession wholePacket;
        setIssuedRevisions(wholePacket,{{"codec",1}});
        wholePacket.ApplyClientInfo(ackReport({{"desktopFps",90}},json::object()));
        const auto sequenceBefore=wholePacket.m_headsetSettingsUpdateRevision;
        for(const json& bad:{json("8"),json(-1),json(UINT64_MAX)}) {
            auto malformed=ackReport({{"codec","hevc"},{"desktopFps",120}},{{"codec",1}});
            malformed["ackPcRevisions"]["adaptiveBitrate"]=bad;
            malformed["settingsUpdateRevision"]=sequenceBefore+100;
            const auto direct=malformed;
            wholePacket.Enqueue(std::move(malformed));
            check(wholePacket.m_queue.empty(),"malformed sibling ACK entered the send queue");
            wholePacket.ApplyClientInfo(direct);
            check(wholePacket.StreamSettings().codec=="auto" && wholePacket.StreamSettings().desktopFps==90 &&
                  wholePacket.m_headsetSettingsUpdateRevision==sequenceBefore,
                  "malformed sibling ACK partially applied or advanced the snapshot sequence");
        }
        auto unknown=ackReport({{"codec","hevc"}},json::object());
        unknown["ackPcRevisions"]["futureSetting"]="bad";
        unknown["settingsUpdateRevision"]=sequenceBefore+100;
        wholePacket.ApplyClientInfo(unknown);
        check(wholePacket.StreamSettings().codec=="auto" &&
              wholePacket.m_headsetSettingsUpdateRevision==sequenceBefore,
              "malformed unknown ACK bypassed whole-packet rejection");
        auto recovered=ackReport({{"desktopFps",120}},json::object());
        recovered["settingsUpdateRevision"]=sequenceBefore+1;
        wholePacket.ApplyClientInfo(recovered);
        check(wholePacket.StreamSettings().desktopFps==120,
              "rejected malformed packet poisoned the next valid snapshot");
    }
    {
        ClientSession merge;
        setIssuedRevisions(merge,{{"codec",2},{"adaptiveBitrate",1},{"desktopFps",3}});
        merge.Enqueue(ackReport({{"codec","hevc"}},{{"codec",1}},true));
        merge.Enqueue(ackReport({{"codec","av1"},{"adaptiveBitrate",false}},{{"codec",2},{"adaptiveBitrate",1}},true));
        merge.Enqueue(ackReport({{"desktopFps",90}},{{"desktopFps",3}},true));
        check(!merge.m_queue.empty(),"valid ACK reports were rejected before coalescing");
        check(merge.m_queue.size()==1,"ACK reports did not coalesce");
        const auto& queued=merge.m_queue.front();
        check(queued["settings"]["codec"]==json("av1") && queued["settings"]["adaptiveBitrate"]==json(false) &&
                  queued["settings"]["desktopFps"]==json(90),"coalesced ACK report lost a per-key value");
        check(queued["ackPcRevisions"]["codec"]==json(2) &&
                  queued["ackPcRevisions"]["adaptiveBitrate"]==json(1) &&
                  queued["ackPcRevisions"]["desktopFps"]==json(3),"coalesced ACK report lost a per-key send revision");
        for(const json& bad:{json("8"),json(-1),json(UINT64_MAX)}) {
            auto malformed=ackReport({{"codec","h264"}},{{"codec",3}},true);
            malformed["ackPcRevisions"]["codec"]=bad;
            merge.Enqueue(std::move(malformed));
            check(merge.m_queue.size()==1 && merge.m_queue.front()["settings"]["codec"]==json("av1") &&
                      merge.m_queue.front()["ackPcRevisions"]["codec"]==json(2),
                  "malformed coalesced ACK threw or reused a previous key revision");
        }
    }
    {
        ClientSession legacyValidation;
        legacyValidation.Enqueue(report(legacyValidation,{{"codec","av1"}}));
        const json queuedBefore=legacyValidation.m_queue.front();
        for(const json& bad:{json("8"),json(-1),json(UINT64_MAX),json::array(),json(nullptr)}) {
            auto malformed=report(legacyValidation,{{"codec","hevc"}});
            malformed["_pcRevisions"]["codec"]=bad;
            legacyValidation.Enqueue(std::move(malformed));
            check(legacyValidation.m_queue.size()==1 && legacyValidation.m_queue.front()==queuedBefore,
                  "malformed legacy PC revision changed the pending settings snapshot");
        }
    }
    {
        ClientSession reordered;
        reordered.m_pcRevision=2;
        reordered.m_pcKeyRevisions["codec"]=2;
        json fresh=ackReport({{"codec","av1"}},{{"codec",2}});
        fresh["settingsUpdateRevision"]=2;
        json stale=ackReport({{"codec","hevc"}},{{"codec",1}});
        stale["settingsUpdateRevision"]=1;
        reordered.Enqueue(stale);
        reordered.Enqueue(fresh);
        reordered.Enqueue(stale);
        check(reordered.m_queue.size()==1,"sequenced settings reports did not coalesce");
        const auto& queued=reordered.m_queue.front();
        check(queued["settings"]["codec"]==json("av1") && queued["ackPcRevisions"]["codec"]==json(2) &&
                  queued["settingsUpdateRevision"]==json(2),"stale sequenced report replaced a fresher snapshot");
        reordered.ApplyClientInfo(queued);
        check(reordered.StreamSettings().codec=="av1","fresh sequenced report was not applied");
        reordered.ApplyClientInfo(stale);
        check(reordered.StreamSettings().codec=="av1","stale sequenced report bypassed queue coalescing");
    }
    {
        ClientSession sequencedValidation;
        sequencedValidation.m_pcKeyRevisions["codec"]=7;
        json valid=ackReport({{"codec","av1"}},{{"codec",7}});
        valid["settingsUpdateRevision"]=1;
        sequencedValidation.Enqueue(valid);
        const json queuedBefore=sequencedValidation.m_queue.front();
        json invalid=ackReport({{"codec",123}},{{"codec",7}});
        invalid["settingsUpdateRevision"]=2;
        sequencedValidation.Enqueue(invalid);
        recheck(sequencedValidation.m_queue.size()==1 &&
                sequencedValidation.m_queue.front()==queuedBefore,
                "invalid sequenced replacement evicted the valid queued snapshot");
        sequencedValidation.ApplyClientInfo(invalid);
        recheck(sequencedValidation.m_headsetSettingsUpdateRevision==0,
                "invalid synchronized value advanced the accepted snapshot sequence");
        sequencedValidation.ApplyClientInfo(queuedBefore);
        recheck(sequencedValidation.StreamSettings().codec=="av1",
                "rejected sequenced replacement poisoned the valid pending snapshot");
    }
    {
        SettingsStore::Get().Update([](Settings& s) {
            s.codec="h264"; s.foveaSize=0.35f; s.foveaPeriphery=0.45f; s.adaptiveBitrate=true;
            s.syncedSettingOwners.clear(); s.syncedSettingsRevision=40;
        });
        const auto updatesBefore=SettingsStore::Get().updates;
        SettingsStore::Get().Update([](Settings& s) {
            ApplyPcSettingsEdit(s,json{{"codec","av1"},{"foveaSize",0.40f},{"foveatedEncoding",false}});
        });
        check(SettingsStore::Get().updates==updatesBefore+1,
              "disconnected PC edit did not persist value, owner and revision atomically");
        Settings disconnected=SettingsStore::Get().Snapshot();
        check(disconnected.syncedSettingsRevision==41,
              "disconnected PC edit did not allocate a fresh revision");
        disconnected.syncedSettingOwners["adaptiveBitrate"]="headset";
        SettingsStore::Get().Update([&](Settings& s){s=disconnected;});
        check(SettingsStore::Get().Snapshot().syncedSettingOwners.at("codec")=="pc" &&
                  SettingsStore::Get().Snapshot().syncedSettingOwners.at("gazeFoveation")=="pc",
              "disconnected PC edit did not persist pc ownership");
        ClientSession reconnect;
        reconnect.LoadPersistedPcOwnership();
        check(reconnect.m_ownedSettings.at("codec")==json("av1") &&
                  reconnect.m_ownedSettings.at("foveaSize")==json(0.40f) &&
                  reconnect.m_ownedSettings.at("gazeFoveation")==json(false),
              "fresh session did not preload persisted PC-owned values");
        check(reconnect.m_pcKeyRevisions["codec"]>0 && reconnect.m_pcKeyRevisions["foveaSize"]>0 &&
                  !reconnect.m_ownedSettings.count("adaptiveBitrate"),
              "fresh session did not initialize PC-only revisions");
        reconnect.ApplyClientInfo(ackReport({{"codec","hevc"},{"foveaSize",0.65f},{"adaptiveBitrate",false}},
                                            {{"codec",40},{"foveaSize",40}}));
        check(reconnect.StreamSettings().codec=="av1" && reconnect.StreamSettings().foveaSize==0.40f,
              "old hello snapshot overwrote persisted PC-owned values");
        check(!reconnect.StreamSettings().adaptiveBitrate,"genuine headset-owned key was not adopted");
        reconnect.AdoptHeadsetOwnedSettings();
        const Settings saved=SettingsStore::Get().Snapshot();
        check(saved.codec=="av1" && saved.foveaSize==0.40f && !saved.adaptiveBitrate,
              "reconnect adoption rolled back PC-owned values or dropped headset-owned value");
        Settings roundTrip;
        roundTrip.FromJson(saved.ToJson(false));
        check(roundTrip.codec=="av1" && roundTrip.foveaSize==0.40f &&
                  roundTrip.syncedSettingsRevision==41 &&
                  roundTrip.syncedSettingRevisions.at("codec")==41 &&
                  roundTrip.syncedSettingRevisions.at("foveaSize")==41 &&
                  roundTrip.syncedSettingOwners.at("codec")=="pc",
              "production settings serialization lost value, owner or revision");
        check(saved.syncedSettingOwners.at("codec")=="pc" &&
                  saved.syncedSettingOwners.at("adaptiveBitrate")=="headset",
              "reconnect did not preserve per-key persistent owners");
        check(reconnect.OwnedSettingsJson().at("codec")==json("av1"),
              "fresh session did not publish restored PC ownership");
    }
    {
        Settings legacyRevisions;
        legacyRevisions.syncedSettingsRevision=10;
        legacyRevisions.syncedSettingOwners["codec"]="pc";
        legacyRevisions.syncedSettingOwners["gazeFoveation"]="pc";
        check(MigrateSyncedSettingRevisions(legacyRevisions) &&
              legacyRevisions.syncedSettingRevisions.at("codec")==10 &&
              legacyRevisions.syncedSettingRevisions.at("gazeFoveation")==10,
              "legacy PC-owned keys did not receive a stable per-key revision baseline");
        ApplyPcSettingsEdit(legacyRevisions,json{{"codec","av1"}});
        Settings revisionRoundTrip;
        revisionRoundTrip.FromJson(legacyRevisions.ToJson(false));
        check(revisionRoundTrip.syncedSettingRevisions.at("codec")==11 &&
              revisionRoundTrip.syncedSettingRevisions.at("gazeFoveation")==10,
              "per-key revisions did not survive serialization without advancing unchanged keys");
        Settings malformedRevisions;
        malformedRevisions.FromJson({{"syncedSettingsRevision",12},
            {"syncedSettingOwners",{{"codec","pc"},{"gazeFoveation","pc"}}},
            {"syncedSettingRevisions",{{"codec",UINT64_MAX},{"gazeFoveation",-1},{"futureSetting",5}}}});
        check(malformedRevisions.syncedSettingRevisions.at("codec")==12 &&
              malformedRevisions.syncedSettingRevisions.at("gazeFoveation")==12 &&
              !malformedRevisions.syncedSettingRevisions.contains("futureSetting"),
              "malformed per-key revisions were trusted or unknown keys were persisted");
    }
    {
        Settings migrated;
        migrated.syncedSettingOwners["adaptiveBitrate"]="headset";
        MigrateSyncedSettingOwners(migrated);
        check(migrated.syncedSettingOwners.size()==std::size(kSessionSyncedKeys) &&
              migrated.syncedSettingOwners.at("adaptiveBitrate")=="headset" &&
              migrated.syncedSettingOwners.at("codec")=="headset",
              "legacy unknown ownership did not preserve headset takeover semantics");
        SettingsStore::Get().Update([&](Settings& s){s=migrated;});
        ClientSession legacySession;
        legacySession.LoadPersistedPcOwnership();
        check(legacySession.m_ownedSettings.empty(),
              "legacy settings without ownership evidence were forced onto the headset");
        check(SyncedSettingsRevisionFromJson(json{{"syncedSettingsRevision",42}})==42 &&
              SyncedSettingsRevisionFromJson(json{{"syncedSettingsRevision",UINT64_MAX}})<UINT64_MAX &&
              SyncedSettingsRevisionFromJson(json{{"syncedSettingsRevision",UINT64_MAX-1}})==UINT64_MAX-1 &&
              SyncedSettingsRevisionFromJson(json::object())>1'000'000'000'000ULL,
              "legacy or exhausted settings revision epoch was not monotonic and send-safe");
        SettingsStore::Get().Update([](Settings& s){
            s.syncedSettingsRevision=SyncedSettingsRevisionFromJson(json::object());
            s.syncedSettingOwners["codec"]="pc";
        });
        ClientSession epoch;
        epoch.LoadPersistedPcOwnership();
        check(epoch.m_pcRevision>5,"restored revision remained in legacy session range");
        json legacy{{"type",rc::msg::kUpdateSettings},{"settings",{{"codec","hevc"}}},
                    {"_pcRevisions",{{"codec",5}}}};
        epoch.ApplyClientInfo(legacy);
        check(epoch.m_ownedSettings.count("codec"),"legacy session revision stole restored PC ownership");
    }
    {
        SettingsStore::Get().Update([](Settings& s){for(const char* key:kSessionSyncedKeys)s.syncedSettingOwners[key]="pc";});
        ClientSession malformed;
        malformed.LoadPersistedPcOwnership();
        const auto owned=malformed.m_ownedSettings;
        const auto before=malformed.StreamSettings();
        json currentRevisions=json::object();
        for(const char* key:kSessionSyncedKeys) currentRevisions[key]=malformed.m_pcKeyRevisions[key];
        malformed.ApplyClientInfo(ackReport({{"codec",17},{"tenBit","false"},{"foveaSize",2.0},
                                             {"adaptiveBitrate",false}},currentRevisions));
        check(malformed.m_ownedSettings.count("codec") && malformed.m_ownedSettings.count("tenBit") &&
              malformed.m_ownedSettings.count("foveaSize") &&
              malformed.StreamSettings().codec==before.codec && malformed.StreamSettings().tenBit==before.tenBit &&
              malformed.StreamSettings().foveaSize==before.foveaSize,
              "malformed synchronized values changed PC ownership or session settings");
    }
    {
        SettingsStore::Get().Update([](Settings& s) {
            s.codec="h264"; s.foveatedEncoding=false; s.syncedSettingsRevision=10;
            s.syncedSettingOwners["codec"]="pc";
            s.syncedSettingOwners["gazeFoveation"]="pc";
        });
        ClientSession beforeEdit;
        beforeEdit.LoadPersistedPcOwnership();
        beforeEdit.OwnSyncedSettings({{"codec","av1"}});
        check(beforeEdit.m_pcKeyRevisions["gazeFoveation"]==10,
              "unrelated codec edit advanced the unchanged gaze revision");
        ClientSession reconnect;
        reconnect.LoadPersistedPcOwnership();
        check(reconnect.m_pcKeyRevisions["codec"]==11 && reconnect.m_pcKeyRevisions["gazeFoveation"]==10,
              "reconnect replaced per-key revisions with the unrelated global revision");
        reconnect.ApplyClientInfo(ackReport({{"codec","hevc"},{"gazeFoveation",true}},
                                            {{"codec",10},{"gazeFoveation",10}}));
        check(reconnect.StreamSettings().codec=="av1" && reconnect.m_ownedSettings.count("codec"),
              "reconnect accepted a codec ACK older than its own edit");
        check(reconnect.StreamSettings().gazeFoveation && !reconnect.m_ownedSettings.count("gazeFoveation"),
              "reconnect rejected a legitimate gaze edit acknowledging its unchanged revision");
    }
    {
        SettingsStore::Get().Update([](Settings& s){s.codec="h264";s.foveatedEncoding=false;});
        ClientSession wireAlias;
        wireAlias.OwnSyncedSettings({{"gazeFoveation",true}});
        check(wireAlias.m_settings.gazeFoveation && wireAlias.m_ownedSettings.at("gazeFoveation")==json(true) &&
              wireAlias.m_pcKeyRevisions.at("gazeFoveation")==wireAlias.m_pcRevision &&
              SettingsStore::Get().Snapshot().foveatedEncoding &&
              SettingsStore::Get().Snapshot().syncedSettingOwners.at("gazeFoveation")=="pc",
              "wire gazeFoveation alias did not normalize to PC persistence and session ownership");
        Settings directAlias;
        directAlias.syncedSettingsRevision=20;
        ApplyPcSettingsEdit(directAlias,json{{"gazeFoveation",true}});
        check(directAlias.foveatedEncoding && directAlias.syncedSettingOwners.at("gazeFoveation")=="pc" &&
              directAlias.syncedSettingsRevision==21,
              "direct settings edit did not normalize the wire alias before persistence");
        Settings antiReplay;
        antiReplay.syncedSettingsRevision=70;
        antiReplay.codec="h264";
        const auto applied=ApplyPcSettingsEdit(antiReplay,json{{"codec","av1"},{"syncedSettingsRevision",UINT64_MAX-1}});
        check(antiReplay.syncedSettingsRevision==71 && applied==71,
              "incoming settings payload reset the persisted monotonic revision");
    }
    {
        ClientSession autoFovea;
        SettingsStore::Get().Update([](Settings& s){s.foveatedEncoding=false;});
        const auto before=SettingsStore::Get().Snapshot().syncedSettingsRevision;
        const auto updatesBefore=SettingsStore::Get().updates;
        autoFovea.EnableAutoFoveationLocked();
        const auto saved=SettingsStore::Get().Snapshot();
        check(SettingsStore::Get().updates==updatesBefore+1,
              "auto-foveation value, owner and revision were not persisted atomically");
        check(saved.foveatedEncoding && saved.syncedSettingOwners.at("gazeFoveation")=="pc" &&
              saved.syncedSettingsRevision>before && autoFovea.m_settings.gazeFoveation &&
              autoFovea.m_ownedSettings.at("gazeFoveation")==json(true) &&
              autoFovea.m_pcKeyRevisions.at("gazeFoveation")==autoFovea.m_pcRevision,
              "auto-foveation update split persistent/session ownership or revision state");
        Settings exhausted;
        exhausted.syncedSettingsRevision=UINT64_MAX-1;
        bool revisionRejected=false;
        try { NextSyncedSettingsRevision(exhausted); } catch(const std::overflow_error&) { revisionRejected=true; }
        recheck(revisionRejected && exhausted.syncedSettingsRevision==UINT64_MAX-1,
              "exhausted settings revision wrapped backwards instead of rejecting a new edit");
        Settings rejectedEdit;
        rejectedEdit.syncedSettingsRevision=UINT64_MAX-1;
        rejectedEdit.codec="h264";
        rejectedEdit.syncedSettingOwners["codec"]="headset";
        bool editRejected=false;
        try { ApplyPcSettingsEdit(rejectedEdit,json{{"codec","av1"}}); }
        catch(const std::overflow_error&) { editRejected=true; }
        recheck(editRejected && rejectedEdit.codec=="h264" &&
              rejectedEdit.syncedSettingOwners.at("codec")=="headset",
              "exhausted settings edit partially changed value or ownership");
        Settings lastRevision;
        lastRevision.syncedSettingsRevision=UINT64_MAX-2;
        recheck(NextSyncedSettingsRevision(lastRevision)==UINT64_MAX-1,
              "last send-safe settings revision was not issued exactly once");
    }
    ClientSession queue;
    for(int i=0;i<200;++i) {
        queue.Enqueue(report(queue,{{"adaptiveBitrate",bool(i%2)}}));
        queue.OnStreamProfileChanged();
        queue.OnSettingsChanged({{"adaptiveBitrate",bool(i%2)}});
    }
    check(queue.m_queue.size()==3,"pending queue did not coalesce");
    check(queue.m_queue.front()["settings"]["adaptiveBitrate"]==true,"latest value lost");
    queue.Enqueue({{"type","lifecycle-barrier"}});
    queue.OnStreamProfileChanged();
    check(queue.m_queue.size()==5,"coalescing crossed lifecycle barrier");
    SettingsStore::Get().Update([](Settings& s){ s.recordLogs=false; });
    queue.OnSettingsChanged({{"recordLogs",false}});
    check(queue.hmdLogsClosed==1,"recordLogs=false did not close open hmd log handles");
    ClientSession partial;
    partial.Enqueue(report(partial,{{"codec","hevc"}}));
    partial.OwnSyncedSettings({{"codec","av1"}});
    partial.Enqueue(report(partial,{{"adaptiveBitrate",false}}));
    check(partial.m_queue.size()==1,"partial merge failed");
    partial.ApplyClientInfo(partial.m_queue.front());
    partial.AdoptHeadsetOwnedSettings();
    check(partial.StreamSettings().codec=="av1","merged report upgraded stale field revision");
    check(!partial.StreamSettings().adaptiveBitrate,"partial merge dropped another key");
    check(partial.m_ownedSettings.contains("codec"),"stale report stole ownership");
    for(int i=0;i<40;++i) {
        auto stale=report(partial,{{"adaptiveBitrate",true},{"streamProfile",2},{"desktopFps",60}});
        partial.OwnSyncedSettings({{"adaptiveBitrate",false},{"streamProfile",0},{"desktopFps",90}});
        partial.ApplyClientInfo(stale);
        partial.AdoptHeadsetOwnedSettings();
        check(!SettingsStore::Get().Snapshot().adaptiveBitrate,"stale headset overwrote PC");
        check(partial.SyncedSettingsForUi()["desktopFps"]==90,"UI differs from latest PC setting");
        auto fresh=report(partial,{{"adaptiveBitrate",true},{"streamProfile",2},{"desktopFps",72}});
        partial.ApplyClientInfo(fresh);
        partial.AdoptHeadsetOwnedSettings();
        check(SettingsStore::Get().Snapshot().adaptiveBitrate,"headset true did not persist");
        check(SettingsStore::Get().Snapshot().streamProfile==1,"legacy PC profile was persisted");
        check(partial.SyncedSettingsForUi()["adaptiveBitrate"]==true,"UI differs from latest headset setting");
        check(partial.SyncedSettingsForUi()["desktopFps"]==72,"UI differs from latest headset fps");
        check(partial.SyncedSettingsForUi()["streamProfile"]==1,"legacy profile leaked into UI");
        check(partial.StreamSettings().streamProfile==1,"legacy profile changed session state");
        check(!partial.m_ownedSettings.contains("streamProfile"),"legacy profile retained ownership");
        check(partial.m_pcKeyRevisions["streamProfile"]==0,"legacy profile created a PC revision");
        check(!partial.OwnedSettingsJson().contains("streamProfile"),"legacy profile was pushed back");
    }
    {
        ClientSession pc;
        const json changes{{"foveatedEncoding", false}, {"foveaSize", 0.35f},
                           {"foveaPeriphery", 0.45f}, {"streamAudio", false},
                           {"micPassthrough", false}};
        pc.OwnSyncedSettings(changes);
        const auto stream = pc.StreamSettings();
        check(!stream.gazeFoveation && stream.foveaSize == 0.35f && stream.foveaPeriphery == 0.45f &&
                  !stream.streamAudio && !stream.micPassthrough,
              "PC settings did not mirror into StreamSettings");
        check(pc.m_ownedSettings.at("gazeFoveation") == json(false) &&
                  pc.m_ownedSettings.at("foveaSize") == json(0.35f) &&
                  pc.m_ownedSettings.at("foveaPeriphery") == json(0.45f) &&
                  pc.m_ownedSettings.at("streamAudio") == json(false) &&
                  pc.m_ownedSettings.at("micPassthrough") == json(false),
              "PC foveation/audio ownership was not recorded");
        check(pc.m_pcKeyRevisions["gazeFoveation"] == pc.m_pcRevision &&
                  pc.m_pcKeyRevisions["foveaSize"] == pc.m_pcRevision &&
                  pc.m_pcKeyRevisions["foveaPeriphery"] == pc.m_pcRevision &&
                  pc.m_pcKeyRevisions["streamAudio"] == pc.m_pcRevision &&
                  pc.m_pcKeyRevisions["micPassthrough"] == pc.m_pcRevision,
              "PC foveation/audio revisions were not recorded");
        json sentRevisions = json::object();
        const json owned = pc.OwnedSettingsJson(&sentRevisions);
        check(owned.at("gazeFoveation") == json(false) && owned.at("foveaSize") == json(0.35f) &&
                  owned.at("foveaPeriphery") == json(0.45f) && owned.at("streamAudio") == json(false) &&
                  owned.at("micPassthrough") == json(false),
              "PC-owned wire settings did not publish the headset values");
        check(sentRevisions.at("gazeFoveation") == json(pc.m_pcRevision) &&
                  sentRevisions.at("foveaSize") == json(pc.m_pcRevision) &&
                  sentRevisions.at("streamAudio") == json(pc.m_pcRevision),
              "server.info snapshot did not publish per-key send revisions");
        const json status = pc.StatusJson();
        check(status.at("headsetFoveaEffective") == json(true) &&
                  status.at("headsetOwnsFoveaSize") == json(false) &&
                  status.at("headsetOwnsFoveaPeriphery") == json(false),
              "effective foveation incorrectly transferred PC-owned slider control");
        pc.m_ownedSettings.erase("foveaSize");
        check(pc.StatusJson().at("headsetOwnsFoveaSize") == json(true) &&
                  pc.StatusJson().at("headsetOwnsFoveaPeriphery") == json(false),
              "StatusJson did not publish independent per-key fovea ownership");
    }
    for (const char* key : {"foveatedEncoding", "foveaSize", "foveaPeriphery", "streamAudio", "micPassthrough"}) {
        ClientSession pc;
        pc.OnSettingsChanged(json{{key, nullptr}});
        check(!pc.m_queue.empty() && std::any_of(pc.m_queue.begin(), pc.m_queue.end(), [](const json& item) {
                  return item.value("type", std::string()) == "_serverInfo";
              }), "PC foveation/audio change did not queue _serverInfo");
    }
    {
        SettingsStore::Get().Update([](Settings& s) {
            s.foveatedEncoding = true;
            s.foveaSize = 0.20f;
            s.foveaPeriphery = 0.25f;
            s.streamAudio = true;
            s.micPassthrough = true;
        });
        ClientSession headset;
        const int beforePushes = App::Get().pushUiCalls;
        headset.HandleMessage(report(headset, {{"gazeFoveation", false}, {"foveaSize", 0.65f},
                                               {"foveaPeriphery", 0.55f}, {"streamAudio", false},
                                               {"micPassthrough", false}}));
        check(App::Get().pushUiCalls > beforePushes, "headset foveation/audio change did not PushUi");
        const json ui = headset.SyncedSettingsForUi();
        check(ui.at("foveatedEncoding") == json(false) && ui.at("foveaSize") == json(0.65f) &&
                  ui.at("foveaPeriphery") == json(0.55f) && ui.at("streamAudio") == json(false) &&
                  ui.at("micPassthrough") == json(false),
              "SyncedSettingsForUi did not expose headset-effective values");
        const Settings saved = SettingsStore::Get().Snapshot();
        check(!saved.foveatedEncoding && saved.foveaSize == 0.65f && saved.foveaPeriphery == 0.55f &&
                  !saved.streamAudio && !saved.micPassthrough,
              "headset-owned foveation/audio values were not persisted");
    }
    {
        ClientSession pc;
        const auto stale = report(pc, {{"gazeFoveation", true}, {"foveaSize", 0.20f},
                                       {"foveaPeriphery", 0.25f}, {"streamAudio", true},
                                       {"micPassthrough", true}});
        pc.OwnSyncedSettings({{"foveatedEncoding", false}, {"foveaSize", 0.35f},
                              {"foveaPeriphery", 0.45f}, {"streamAudio", false},
                              {"micPassthrough", false}});
        pc.ApplyClientInfo(stale);
        check(pc.m_ownedSettings.count("gazeFoveation") && pc.m_ownedSettings.count("foveaSize") &&
                  pc.m_ownedSettings.count("foveaPeriphery") && pc.m_ownedSettings.count("streamAudio") &&
                  pc.m_ownedSettings.count("micPassthrough"),
              "stale headset report stole PC foveation/audio ownership");
        check(!pc.StreamSettings().gazeFoveation && pc.StreamSettings().foveaSize == 0.35f &&
                  pc.StreamSettings().foveaPeriphery == 0.45f && !pc.StreamSettings().streamAudio &&
                  !pc.StreamSettings().micPassthrough,
              "stale headset report overwrote newer PC foveation/audio values");
    }
    ClientSession legacyOnly;
    legacyOnly.m_desktop[1]=std::make_unique<FakeDesktop>();
    legacyOnly.HandleMessage(report(legacyOnly,{{"streamProfile",2}}));
    check(!legacyOnly.m_restartVr && !legacyOnly.m_restartDesktop,"legacy profile rebuilt video");
    check(legacyOnly.m_queue.empty(),"legacy profile pushed UI");
    ClientSession concurrent;
    for(int i=0;i<40;++i) {
        const auto waitingReport=report(concurrent,{{"adaptiveBitrate",true}});
        auto pc=std::async(std::launch::async,[&]{
            concurrent.OwnSyncedSettings({{"adaptiveBitrate",false}});
        });
        auto headset=std::async(std::launch::async,[&]{
            concurrent.ApplyClientInfo(waitingReport);
            concurrent.AdoptHeadsetOwnedSettings();
        });
        pc.get(); headset.get();
        check(!SettingsStore::Get().Snapshot().adaptiveBitrate,"concurrent old report overwrote PC save");
        check(concurrent.SyncedSettingsForUi()["adaptiveBitrate"]==false,"concurrent UI snapshot mismatch");
    }
    ClientSession cooldown;
    cooldown.m_lastSettingsRestartNs=rc::NowNs();
    cooldown.ScheduleVideoRestart(true,false);
    check(cooldown.m_restartDueNs>=cooldown.m_lastSettingsRestartNs+3'000'000'000LL,"cooldown was shortened");
    cooldown.ScheduleVideoRestart(false,true);
    check(cooldown.m_restartVr && cooldown.m_restartDesktop,"cooldown dropped a dirty stream");
    ClientSession audio;
    audio.OnSettingsChanged({{"pcName","name"}});
    check(audio.m_queue.size()==1 && audio.m_queue.front()["type"]=="_serverInfo","unrelated edit rebuilt audio");
    ClientSession batch;
    batch.m_desktop[1]=std::make_unique<FakeDesktop>();
    batch.HandleMessage(report(batch,{{"codec","hevc"}}));
    check(batch.m_restartVr && batch.m_restartDesktop,"combined change lost a stream restart");
    check(batch.vrRestarts==0,"headset handler restarted immediately");
    ClientSession burst;
    burst.m_desktop[1]=std::make_unique<FakeDesktop>();
    burst.Start();
    const auto start=std::chrono::steady_clock::now();
    for(int i=0;i<20;++i) {
        burst.Enqueue(report(burst,{{"adaptiveBitrate",bool(i%2)}}));
        burst.OnStreamProfileChanged();
        std::this_thread::sleep_for(100ms);
    }
    const auto last=std::chrono::steady_clock::now();
    std::this_thread::sleep_for(500ms);
    const auto drain=std::chrono::steady_clock::now();
    {
        std::lock_guard lock(burst.m_queueMutex);
        check(burst.m_queue.empty() && burst.m_restartDueNs==0,"burst not drained");
    }
    check(burst.vrRestarts>0 && burst.vrRestarts<=2,"burst exceeds two VR rebuilds");
    check(burst.desktopRestarts==burst.vrRestarts,"batch split VR and desktop rebuilds");
    check(burst.errors==0,"worker exception");
    burst.Close();
    ClientSession idle;
    idle.m_vr.reset();
    idle.RestartVideoForProfile(true,true);
    check(idle.vrRestarts==0 && idle.desktopRestarts==0,"idle edit started streaming");
    ClientSession cancel;
    cancel.ScheduleVideoRestart(true,true);
    const auto closing=std::chrono::steady_clock::now();
    cancel.Start();
    cancel.Close();
    check(std::chrono::steady_clock::now()-closing<100ms,"close waits for debounce");
    {
        ClientSession futureAck;
        futureAck.OwnSyncedSettings({{"codec","hevc"}});
        const auto poisoned=ackReport({{"codec","av1"}},{{"codec",UINT64_MAX-1}});
        futureAck.ApplyClientInfo(poisoned);
        recheck(futureAck.m_ownedSettings.count("codec") && futureAck.StreamSettings().codec=="hevc",
              "unissued future ACK stole PC ownership");
        futureAck.OwnSyncedSettings({{"codec","h264"}});
        futureAck.ApplyClientInfo(ackReport({{"codec","av1"}},{{"codec",UINT64_MAX-1}}));
        recheck(futureAck.m_ownedSettings.count("codec") && futureAck.StreamSettings().codec=="h264",
              "replayed future ACK rolled back a newer PC edit");
    }
    {
        const auto path=rcs::DataDir() / "settings.json";
        std::filesystem::create_directories(path.parent_path());
        json owners=json::object();
        for(const char* key:kSessionSyncedKeys) owners[key]="headset";
        owners["codec"]="pc";
        json malformed={{"serverId","persisted-fixture"},{"pcName","Fixture"},{"codec","hevc"},
                        {"syncedSettingsRevision",50},{"syncedSettingOwners",owners},
                        {"syncedSettingRevisions",{{"codec","bad"}}}};
        { std::ofstream out(path,std::ios::binary|std::ios::trunc); out<<malformed.dump(2); }
        SettingsStore::Get().Load(false);
        std::ifstream saved(path,std::ios::binary);
        const json repaired=json::parse(std::istreambuf_iterator<char>(saved),std::istreambuf_iterator<char>());
        const bool repairedRevision=repaired.at("syncedSettingRevisions").at("codec").is_number_unsigned();
        recheck(repairedRevision,
              "production SettingsStore::Load did not persist a repaired malformed PC revision");
        if(repairedRevision) {
            const auto baseline=repaired.at("syncedSettingRevisions").at("codec").get<uint64_t>();
            SettingsStore::Get().Load(false);
            recheck(SettingsStore::Get().Snapshot().syncedSettingRevisions.at("codec")==baseline,
                  "repaired PC revision changed across a second production load");
        }
    }
    {
        const auto path=rcs::DataDir() / "settings.json";
        std::filesystem::create_directories(path.parent_path());
        json owners=json::object();
        for(const char* key:kSessionSyncedKeys) owners[key]="headset";
        owners["codec"]="pc";
        const uint64_t highRevision=SyncedSettingsRevisionEpoch()+100000;
        for(const json& global:{json(nullptr),json("bad"),json(-1),json(UINT64_MAX),json(0),json(highRevision-1)}) {
            json persisted={{"serverId","global-revision-fixture"},{"pcName","Fixture"},{"codec","hevc"},
                            {"syncedSettingOwners",owners},{"syncedSettingRevisions",{{"codec",highRevision}}}};
            if(!global.is_null()) persisted["syncedSettingsRevision"]=global;
            { std::ofstream out(path,std::ios::binary|std::ios::trunc); out<<persisted.dump(2); }
            SettingsStore::Get().Load(false);
            std::ifstream saved(path,std::ios::binary);
            const json repaired=json::parse(std::istreambuf_iterator<char>(saved),std::istreambuf_iterator<char>());
            const bool validGlobal=repaired.contains("syncedSettingsRevision") &&
                repaired.at("syncedSettingsRevision").is_number_unsigned() &&
                repaired.at("syncedSettingsRevision").get<uint64_t>()>=highRevision;
            recheck(validGlobal && SettingsStore::Get().Snapshot().syncedSettingsRevision>=highRevision &&
                    SettingsStore::Get().Snapshot().syncedSettingRevisions.at("codec")==highRevision,
                  "production load did not persist a global revision above every per-key barrier");
            if(validGlobal) {
                const auto baseline=repaired.at("syncedSettingsRevision").get<uint64_t>();
                SettingsStore::Get().Load(false);
                recheck(SettingsStore::Get().Snapshot().syncedSettingsRevision==baseline,
                      "reconciled global revision changed across a second production load");
            }
        }
    }
    {
        const auto path=rcs::DataDir() / "settings.json";
        std::filesystem::create_directories(path.parent_path());
        json owners=json::object();
        for(const char* key:kSessionSyncedKeys) owners[key]="headset";
        const std::vector<json> replacementMaps={json::object(),json(nullptr),json("bad"),json::array()};
        for(size_t variant=0;variant<replacementMaps.size();++variant) {
            json first={{"serverId","reload-fixture"},{"pcName","Fixture"},{"codec","hevc"},
                        {"syncedSettingsRevision",UINT64_MAX-1},{"syncedSettingOwners",owners},
                        {"syncedSettingRevisions",{{"codec",UINT64_MAX-1}}}};
            first["syncedSettingOwners"]["codec"]="pc";
            { std::ofstream out(path,std::ios::binary|std::ios::trunc); out<<first.dump(2); }
            SettingsStore::Get().Load(false);
            recheck(SettingsStore::Get().Snapshot().syncedSettingRevisions.at("codec")==UINT64_MAX-1,
                  "high revision fixture did not load before the replacement snapshot");
            json replacement={{"serverId","reload-fixture"},{"pcName","Fixture"},{"codec","hevc"},
                              {"syncedSettingsRevision",1},{"syncedSettingOwners",owners}};
            if(variant!=0) replacement["syncedSettingRevisions"]=replacementMaps[variant];
            { std::ofstream out(path,std::ios::binary|std::ios::trunc); out<<replacement.dump(2); }
            SettingsStore::Get().Load(false);
            auto reloaded=SettingsStore::Get().Snapshot();
            recheck(!reloaded.syncedSettingRevisions.contains("codec") &&
                    reloaded.syncedSettingOwners.at("codec")=="headset" && reloaded.syncedSettingsRevision==1,
                  "replacement load retained stale per-key metadata from the previous snapshot");
            bool editSucceeded=false;
            try { ApplyPcSettingsEdit(reloaded,json{{"codec","av1"}}); editSucceeded=true; }
            catch(const std::exception&) {}
            recheck(editSucceeded,"stale in-memory revision exhausted a replacement settings snapshot");
        }
    }
    {
        const std::vector<std::pair<std::string,json>> malformedValues={
            {"codec",17},{"codec",nullptr},{"codec","bogus"},{"tenBit","false"},
            {"adaptiveBitrate",nullptr},{"desktopFps",-1},{"desktopFps",241},{"desktopFps",60.5},
            {"gazeFoveation",1},{"foveatedEncoding",nullptr},{"foveaSize",-0.1},
            {"foveaPeriphery",1.1},{"streamAudio","true"},{"micPassthrough",0}};
        for(const auto& [key,value]:malformedValues) {
            Settings baseline;
            baseline.codec="h264"; baseline.tenBit=false; baseline.adaptiveBitrate=true;
            baseline.desktopFps=60; baseline.foveatedEncoding=false;
            baseline.foveaSize=0.35f; baseline.foveaPeriphery=0.45f;
            baseline.streamAudio=false; baseline.micPassthrough=false;
            baseline.syncedSettingsRevision=10;
            for(const char* synced:kSessionSyncedKeys) {
                baseline.syncedSettingOwners[synced]="headset";
                baseline.syncedSettingRevisions[synced]=5;
            }
            bool rejected=false;
            try { ApplyPcSettingsEdit(baseline,json{{key,value}}); }
            catch(const std::invalid_argument&) { rejected=true; }
            const std::string canonical=key=="gazeFoveation"||key=="foveatedEncoding"?"gazeFoveation":key;
            recheck(rejected && baseline.codec=="h264" && !baseline.tenBit && baseline.adaptiveBitrate &&
                    baseline.desktopFps==60 && !baseline.foveatedEncoding &&
                    baseline.foveaSize==0.35f && baseline.foveaPeriphery==0.45f &&
                    !baseline.streamAudio && !baseline.micPassthrough &&
                    baseline.syncedSettingsRevision==10 &&
                    baseline.syncedSettingRevisions.at(canonical)==5 &&
                    baseline.syncedSettingOwners.at(canonical)=="headset",
                  "malformed synchronized PC value changed state or advanced ownership/revision");
        }
    }
    {
        SettingsStore::Get().Update([](Settings& s) {
            s.codec="h264"; s.recordLogs=false; s.syncedSettingsRevision=UINT64_MAX-1;
            for(const char* key:kSessionSyncedKeys) {
                s.syncedSettingOwners[key]="pc";
                s.syncedSettingRevisions[key]=UINT64_MAX-1;
            }
        });
        const auto before=SettingsStore::Get().Snapshot();
        const auto updatesBefore=SettingsStore::Get().updates;
        g_recordLogs=false; closeStreamerLogCalls=0;
        UiFixture disconnected;
        disconnected.Handle({{"type","setSettings"},{"requestId","disconnected-overflow"},
                             {"settings",{{"codec","av1"},{"recordLogs",true}}}});
        check(disconnected.replies.size()==1 && disconnected.replies.front().at("ok")==json(false) &&
              disconnected.replies.front().at("requestId")=="disconnected-overflow" &&
              disconnected.sideEffects==0 && SettingsStore::Get().updates==updatesBefore &&
              SettingsStore::Get().Snapshot().codec==before.codec && !g_recordLogs && closeStreamerLogCalls==0,
              "disconnected exhausted setSettings did not stop after exactly one error reply");
        auto session=std::make_shared<ClientSession>();
        session->LoadPersistedPcOwnership();
        const auto sessionRevision=session->m_pcRevision;
        const auto ownedBefore=session->m_ownedSettings;
        UiFixture connected;
        connected.m_server.session=session;
        connected.Handle({{"type","setSettings"},{"requestId","connected-overflow"},
                          {"settings",{{"codec","av1"},{"recordLogs",true}}}});
        check(connected.replies.size()==1 && connected.replies.front().at("ok")==json(false) &&
              connected.replies.front().at("requestId")=="connected-overflow" &&
              connected.sideEffects==0 && SettingsStore::Get().updates==updatesBefore &&
              session->m_pcRevision==sessionRevision && session->m_ownedSettings==ownedBefore &&
              session->StreamSettings().codec=="h264" && session->m_queue.empty() &&
              !g_recordLogs && closeStreamerLogCalls==0,
              "connected exhausted setSettings did not stop after exactly one error reply");
    }
    {
        // logLevel publish path (review P2-c/P2-d): the setSettings handler publishes the
        // PERSISTED tier through the real util_log_filter.h clamp, never the raw request.
        auto session=std::make_shared<ClientSession>();
        session->LoadPersistedPcOwnership();
        UiFixture fx;
        fx.m_server.session=session;
        g_logLevel=logfilter::kDetailStandard;
        fx.Handle({{"type","setSettings"},{"requestId","loglevel-0"},{"settings",{{"logLevel",0}}}});
        check(g_logLevel==0 && SettingsStore::Get().Snapshot().logLevel==0,
              "setSettings logLevel=0 did not publish the minimal tier to the sink");
        fx.Handle({{"type","setSettings"},{"requestId","loglevel-7"},{"settings",{{"logLevel",7}}}});
        check(g_logLevel==2 && SettingsStore::Get().Snapshot().logLevel==2,
              "out-of-range logLevel=7 did not clamp to full(2) in both store and sink");
        const int beforeBadType=g_logLevel;
        fx.Handle({{"type","setSettings"},{"requestId","loglevel-str"},{"settings",{{"logLevel","minimal"}}}});
        check(g_logLevel==beforeBadType && SettingsStore::Get().Snapshot().logLevel==2,
              "a wrong-typed logLevel changed the published tier or the stored value");
        fx.Handle({{"type","setSettings"},{"requestId","loglevel-1"},{"settings",{{"logLevel",1}}}});
        check(g_logLevel==1 && SettingsStore::Get().Snapshot().logLevel==1,
              "setSettings logLevel=1 did not restore the standard tier");
    }
    {
        ClientSession futureSequence;
        futureSequence.m_pcKeyRevisions["codec"]=7;
        json valid=ackReport({{"codec","av1"}},{{"codec",7}});
        valid["settingsUpdateRevision"]=1;
        futureSequence.Enqueue(valid);
        const json queuedBefore=futureSequence.m_queue.front();
        json future=ackReport({{"codec","h264"}},{{"codec",UINT64_MAX-1}});
        future["settingsUpdateRevision"]=2;
        futureSequence.Enqueue(future);
        check(futureSequence.m_queue.size()==1 && futureSequence.m_queue.front()==queuedBefore,
              "future ACK evicted a valid queued snapshot");
        futureSequence.ApplyClientInfo(future);
        recheck(futureSequence.m_headsetSettingsUpdateRevision==0,
              "future ACK advanced the accepted snapshot sequence");
        futureSequence.ApplyClientInfo(queuedBefore);
        recheck(futureSequence.StreamSettings().codec=="av1",
              "future ACK poisoned the valid pending snapshot");
        auto futureAckOnly=ackReport(json::object(),{{"codec",UINT64_MAX-1}},true);
        futureAckOnly["settingsUpdateRevision"]=3;
        futureSequence.Enqueue(futureAckOnly);
        recheck(futureSequence.m_queue.size()==1 && futureSequence.m_queue.front()==queuedBefore,
              "ACK-only future revision bypassed the issued-revision bound");
    }
    {
        SettingsStore::Get().Update([](Settings& s) {
            s.codec="h264"; s.foveatedEncoding=false; s.syncedSettingsRevision=20;
            for(const char* key:kSessionSyncedKeys) {
                s.syncedSettingOwners[key]="pc";
                s.syncedSettingRevisions[key]=10;
            }
        });
        const auto before=SettingsStore::Get().Snapshot();
        auto session=std::make_shared<ClientSession>();
        session->LoadPersistedPcOwnership();
        const auto sessionRevision=session->m_pcRevision;
        const auto ownedBefore=session->m_ownedSettings;
        g_recordLogs=false; closeStreamerLogCalls=0;
        rcs::g_failSettingsWrite=true;
        UiFixture disconnected;
        disconnected.Handle({{"type","setSettings"},{"requestId","disconnected-write-failure"},
                             {"settings",{{"codec","av1"},{"recordLogs",true}}}});
        check(disconnected.replies.size()==1 && disconnected.replies.front().at("ok")==json(false) &&
              disconnected.sideEffects==0 && SettingsStore::Get().Snapshot().ToJson(false)==before.ToJson(false) &&
              !g_recordLogs && closeStreamerLogCalls==0,
              "failed persistence reported success or retained the disconnected mutation");
        UiFixture connected;
        connected.m_server.session=session;
        connected.Handle({{"type","setSettings"},{"requestId","connected-write-failure"},
                          {"settings",{{"codec","av1"},{"recordLogs",true}}}});
        check(connected.replies.size()==1 && connected.replies.front().at("ok")==json(false) &&
              connected.sideEffects==0 && SettingsStore::Get().Snapshot().ToJson(false)==before.ToJson(false) &&
              session->m_pcRevision==sessionRevision && session->m_ownedSettings==ownedBefore &&
              session->StreamSettings().codec=="h264" && !g_recordLogs && closeStreamerLogCalls==0,
              "failed persistence published connected ownership/revision or reported success");
        rcs::g_failSettingsWrite=false;
        UiFixture alias;
        alias.Handle({{"type","setSettings"},{"requestId","alias-normalization"},
                      {"settings",{{"gazeFoveation",true}}}});
        check(alias.replies.size()==1 && alias.replies.front().at("ok")==json(true) &&
              alias.lastChanges.contains("foveatedEncoding") && !alias.lastChanges.contains("gazeFoveation") &&
              SettingsStore::Get().Snapshot().foveatedEncoding,
              "wire alias was not normalized before persistence and side effects");
    }
    {
        const std::vector<json> malformedContainers={json(nullptr),json(7),json("bad"),json::array()};
        for(size_t variant=0;variant<malformedContainers.size();++variant) {
            SettingsStore::Get().Update([](Settings& s) {
                s.codec="h264"; s.recordLogs=false; s.syncedSettingsRevision=40;
                s.syncedSettingOwners["codec"]="pc"; s.syncedSettingRevisions["codec"]=40;
            });
            const auto before=SettingsStore::Get().Snapshot();
            const auto updatesBefore=SettingsStore::Get().updates;
            g_recordLogs=false; closeStreamerLogCalls=0;
            UiFixture disconnected;
            disconnected.Handle({{"type","setSettings"},{"requestId","bad-container-disconnected"},
                                 {"settings",malformedContainers[variant]}});
            const std::string disconnectedMessage="non-object setSettings.settings reached disconnected persistence: variant "+std::to_string(variant);
            recheck(disconnected.replies.size()==1 && disconnected.replies.front().at("ok")==json(false) &&
                    disconnected.replies.front().value("error","")=="settings must be an object" &&
                    disconnected.sideEffects==0 && SettingsStore::Get().updates==updatesBefore &&
                    SettingsStore::Get().Snapshot().ToJson(false)==before.ToJson(false) &&
                    !g_recordLogs && closeStreamerLogCalls==0,
                    disconnectedMessage.c_str());
            auto session=std::make_shared<ClientSession>();
            session->LoadPersistedPcOwnership();
            const auto sessionRevision=session->m_pcRevision;
            const auto ownedBefore=session->m_ownedSettings;
            UiFixture connected;
            connected.m_server.session=session;
            connected.Handle({{"type","setSettings"},{"requestId","bad-container-connected"},
                              {"settings",malformedContainers[variant]}});
            const std::string connectedMessage="non-object setSettings.settings reached connected session/revision side effects: variant "+std::to_string(variant);
            recheck(connected.replies.size()==1 && connected.replies.front().at("ok")==json(false) &&
                    connected.replies.front().value("error","")=="settings must be an object" &&
                    connected.sideEffects==0 && SettingsStore::Get().updates==updatesBefore &&
                    SettingsStore::Get().Snapshot().ToJson(false)==before.ToJson(false) &&
                    session->m_pcRevision==sessionRevision && session->m_ownedSettings==ownedBefore &&
                    session->StreamSettings().codec=="h264" && session->m_queue.empty() &&
                    !g_recordLogs && closeStreamerLogCalls==0,
                    connectedMessage.c_str());
        }
    }
    {
        SettingsStore::Get().Update([](Settings& s) {
            s.trustedDevices={{"fixture","Fixture","Model",1,2,"key"}};
        });
        const auto before=SettingsStore::Get().Snapshot();
        const auto updatesBefore=SettingsStore::Get().updates;
        rcs::g_failSettingsWrite=true;
        UiFixture failed;
        failed.RemoveTrusted("fixture");
        recheck(failed.replies.size()==1 && failed.replies.front().at("ok")==json(false) &&
                failed.replies.front().value("error","")=="Failed to save settings" &&
                SettingsStore::Get().updates==updatesBefore+1 &&
                SettingsStore::Get().Snapshot().ToJson(false)==before.ToJson(false),
                "removeTrusted reported success or retained a mutation after persistence failure");
        rcs::g_failSettingsWrite=false;
        UiFixture recovered;
        recovered.RemoveTrusted("fixture");
        check(recovered.replies.size()==1 && recovered.replies.front().at("ok")==json(true) &&
              SettingsStore::Get().Snapshot().trustedDevices.empty(),
              "removeTrusted could not commit after persistence recovered");
    }
    {
        SettingsStore::Get().Update([](Settings& s) {
            s.codec="h264"; s.syncedSettingsRevision=5;
            s.syncedSettingOwners["codec"]="pc"; s.syncedSettingRevisions["codec"]=5;
        });
        ClientSession failedAdoption;
        failedAdoption.LoadPersistedPcOwnership();
        failedAdoption.m_ownershipNoticeNs["codec"]=123;
        const auto beforeSettings=failedAdoption.StreamSettings();
        const auto beforeOwned=failedAdoption.m_ownedSettings;
        const auto beforeNotices=failedAdoption.m_ownershipNoticeNs;
        const auto beforeStore=SettingsStore::Get().Snapshot().ToJson(false);
        auto takeover=ackReport({{"codec","hevc"}},{{"codec",5}});
        takeover["settingsUpdateRevision"]=1;
        const auto uiBefore=App::Get().pushUiCalls;
        rcs::g_failSettingsWrite=true;
        failedAdoption.HandleMessage(takeover);
        recheck(failedAdoption.StreamSettings().codec==beforeSettings.codec &&
                failedAdoption.m_ownedSettings==beforeOwned &&
                failedAdoption.m_ownershipNoticeNs==beforeNotices &&
                failedAdoption.m_headsetSettingsUpdateRevision==0,
                "failed headset adoption changed session settings, ownership, notices or snapshot sequence");
        recheck(SettingsStore::Get().Snapshot().ToJson(false)==beforeStore,
                "failed headset adoption changed persisted settings");
        recheck(!failedAdoption.m_restartVr && !failedAdoption.m_restartDesktop &&
                failedAdoption.m_queue.empty() && failedAdoption.sentControls==0 &&
                App::Get().pushUiCalls==uiBefore,
                "failed headset adoption published UI, notices, audio or video restarts");
        rcs::g_failSettingsWrite=false;
        failedAdoption.HandleMessage(takeover);
        recheck(failedAdoption.StreamSettings().codec=="hevc" &&
                !failedAdoption.m_ownedSettings.count("codec") &&
                failedAdoption.m_headsetSettingsUpdateRevision==1 &&
                SettingsStore::Get().Snapshot().codec=="hevc" &&
                SettingsStore::Get().Snapshot().syncedSettingOwners.at("codec")=="headset" &&
                failedAdoption.m_restartVr && failedAdoption.m_restartDesktop &&
                App::Get().pushUiCalls==uiBefore+1,
                "same snapshot could not commit after a failed adoption was rolled back");
    }
    {
        ClientSession ackOnly;
        setIssuedRevisions(ackOnly,{{"codec",5},{"desktopFps",4}});
        ackOnly.Enqueue(ackReport({{"codec","hevc"}},{{"codec",4}},true));
        ackOnly.Enqueue(ackReport({{"desktopFps",90}},{{"codec",5},{"desktopFps",4}},true));
        check(!ackOnly.m_queue.empty(),"valid ACK-only reports were rejected before coalescing");
        const json queued=ackOnly.m_queue.front();
        recheck(!queued.at("settings").contains("codec") && queued.at("ackPcRevisions").at("codec")==json(5) &&
                queued.at("settings").at("desktopFps")==json(90),
                "ACK-only legacy merge attached a newer ACK to an older queued value");
        ackOnly.ApplyClientInfo(queued);
        recheck(ackOnly.StreamSettings().codec=="auto" && ackOnly.StreamSettings().desktopFps==90,
                "ACK-only legacy merge applied a value that had been superseded");
    }
    {
        ClientSession mixedFields;
        setIssuedRevisions(mixedFields,{{"codec",5}});
        auto queuedLegacy=ackReport({{"codec","hevc"}},{{"codec",4}},true);
        queuedLegacy.erase("ackPcRevisions");
        queuedLegacy["_pcRevisions"]=json{{"codec",4}};
        mixedFields.Enqueue(std::move(queuedLegacy));
        mixedFields.Enqueue(ackReport(json::object(),{{"codec",5}},true));
        check(!mixedFields.m_queue.empty(),"valid mixed ACK fields were rejected before coalescing");
        const json queued=mixedFields.m_queue.front();
        recheck(queued.contains("ackPcRevisions") && !queued.contains("_pcRevisions") &&
                queued.at("ackPcRevisions").at("codec")==json(5) && !queued.at("settings").contains("codec"),
                "legacy and modern ACK fields mixed across queued value/revision decisions");
    }
    {
        SettingsStore::Get().Update([](Settings& s) {
            s.codec="av1";
            s.syncedSettingsRevision=10;
            s.syncedSettingOwners["codec"]="headset";
            s.syncedSettingRevisions["codec"]=10;
        });
        ClientSession headsetOwnedReconnect;
        headsetOwnedReconnect.LoadPersistedPcOwnership();
        recheck(headsetOwnedReconnect.m_pcKeyRevisions["codec"]==10 &&
                !headsetOwnedReconnect.m_ownedSettings.count("codec"),
                "reconnect dropped the issued revision for a persisted headset-owned key");
        headsetOwnedReconnect.ApplyClientInfo(ackReport({{"codec","av1"}},{{"codec",10}}));
        recheck(headsetOwnedReconnect.StreamSettings().codec=="av1" &&
                !headsetOwnedReconnect.m_ownedSettings.count("codec"),
                "retained headset ACK caused reconnect to erase the persisted headset-owned value");
        headsetOwnedReconnect.AdoptHeadsetOwnedSettings();
        recheck(SettingsStore::Get().Snapshot().codec=="av1" &&
                SettingsStore::Get().Snapshot().syncedSettingOwners.at("codec")=="headset",
                "reconnect adoption replaced a retained headset-owned value with the session default");
        SettingsStore::Get().Update([](Settings& s) { s.codec="av1"; });
        ClientSession rejectedReconnect;
        rejectedReconnect.LoadPersistedPcOwnership();
        auto rejectedInfo=ackReport({{"codec","av1"}},json::object());
        rejectedInfo.erase("ackPcRevisions");
        rejectedReconnect.ApplyClientInfo(rejectedInfo);
        rejectedReconnect.AdoptHeadsetOwnedSettings();
        recheck(SettingsStore::Get().Snapshot().codec=="av1",
                "rejected client.info adopted session defaults over a persisted headset-owned value");
        SettingsStore::Get().Update([](Settings& s) { s.codec="av1"; });
        ClientSession malformedReconnect;
        malformedReconnect.LoadPersistedPcOwnership();
        auto malformedInfo=ackReport({{"codec","av1"}},json::object());
        malformedInfo["ackPcRevisions"]=json::array();
        malformedReconnect.ApplyClientInfo(malformedInfo);
        malformedReconnect.AdoptHeadsetOwnedSettings();
        recheck(SettingsStore::Get().Snapshot().codec=="av1",
                "malformed client.info adopted session defaults over a persisted headset-owned value");
    }
    {
        SettingsStore::Get().Update([](Settings& s) { s.codec="h264"; });
        ClientSession pcEdit;
        pcEdit.OwnSyncedSettings({{"codec","av1"}});
        const auto issued=pcEdit.m_pcKeyRevisions.at("codec");
        pcEdit.ApplyClientInfo(ackReport({{"codec","hevc"}},{{"codec",issued}}));
        recheck(!pcEdit.m_ownedSettings.count("codec") &&
                SettingsStore::Get().Snapshot().syncedSettingOwners.at("codec")=="headset" &&
                SettingsStore::Get().Snapshot().syncedSettingRevisions.at("codec")==issued,
                "headset takeover did not retain the previously issued PC revision");

        ClientSession freshHeadset;
        freshHeadset.LoadPersistedPcOwnership();
        recheck(freshHeadset.m_pcKeyRevisions.at("codec")==issued &&
                !freshHeadset.m_ownedSettings.count("codec"),
                "fresh headset reconnect lost the historical revision or PC ownership");
        auto emptyAck=ackReport({{"codec","h264"}},json::object());
        freshHeadset.ApplyClientInfo(emptyAck);
        recheck(freshHeadset.StreamSettings().codec=="h264" &&
                !freshHeadset.m_ownedSettings.count("codec") &&
                freshHeadset.m_pcKeyRevisions.at("codec")==issued,
                "fresh headset empty ACK discarded a valid headset-owned edit");
        auto futureAck=ackReport({{"codec","hevc"}},{{"codec",issued+1}});
        freshHeadset.ApplyClientInfo(futureAck);
        recheck(freshHeadset.StreamSettings().codec=="h264",
                "headset-owned edit bypassed the issued ACK upper bound");
    }
    {
        ClientSession unissuedAck;
        unissuedAck.m_pcRevision=10;
        auto fabricated=ackReport(json::object(),{{"desktopFps",5}});
        unissuedAck.Enqueue(fabricated);
        recheck(unissuedAck.m_queue.empty(),
                "in-range ACK for a never-issued key entered the settings queue");
        unissuedAck.ApplyClientInfo(fabricated);
        recheck(unissuedAck.m_headsetSettingsUpdateRevision==0,
                "in-range ACK for a never-issued key advanced the accepted snapshot sequence");
    }
    {
        ClientSession sequencedAckOnly;
        setIssuedRevisions(sequencedAckOnly,{{"codec",6},{"desktopFps",6},{"tenBit",2}});
        auto full=ackReport({{"codec","hevc"},{"desktopFps",90}},{{"codec",4},{"desktopFps",4}});
        full["settingsUpdateRevision"]=1;
        sequencedAckOnly.Enqueue(full);
        auto emptyAckOnly=ackReport(json::object(),{{"codec",5},{"desktopFps",5},{"tenBit",1}});
        emptyAckOnly["settingsUpdateRevision"]=2;
        sequencedAckOnly.Enqueue(emptyAckOnly);
        check(!sequencedAckOnly.m_queue.empty(),"sequenced ACK-only update was rejected");
        const json afterEmpty=sequencedAckOnly.m_queue.front();
        recheck(afterEmpty.at("settings").value("codec","")=="hevc" &&
                afterEmpty.at("settings").value("desktopFps",0)==90 &&
                afterEmpty.at("ackPcRevisions").value("codec",0)==5 &&
                afterEmpty.at("ackPcRevisions").value("desktopFps",0)==5 &&
                afterEmpty.at("ackPcRevisions").value("tenBit",0)==1 &&
                afterEmpty.at("settingsUpdateRevision")==1,
                "sequenced ACK-only update erased queued snapshot values or changed its sequence");
        auto missingAckOnly=ackReport(json::object(),{{"codec",6},{"desktopFps",6},{"tenBit",2}});
        missingAckOnly.erase("settings");
        missingAckOnly["settingsUpdateRevision"]=3;
        sequencedAckOnly.Enqueue(missingAckOnly);
        const json afterMissing=sequencedAckOnly.m_queue.front();
        recheck(afterMissing.value("settings",json::object()).value("codec","")=="hevc" &&
                afterMissing.value("settings",json::object()).value("desktopFps",0)==90 &&
                afterMissing.at("ackPcRevisions").value("codec",0)==6 &&
                afterMissing.at("ackPcRevisions").value("desktopFps",0)==6 &&
                afterMissing.at("ackPcRevisions").value("tenBit",0)==2 &&
                afterMissing.at("settingsUpdateRevision")==1,
                "missing-settings ACK-only update erased queued snapshot values");
        sequencedAckOnly.ApplyClientInfo(afterMissing);
        recheck(sequencedAckOnly.StreamSettings().codec=="hevc" &&
                sequencedAckOnly.StreamSettings().desktopFps==90 &&
                sequencedAckOnly.m_headsetSettingsUpdateRevision==1,
                "ACK-only merge changed snapshot values or advanced the complete-snapshot sequence");
    }
    {
        ClientSession equalSequenceAck;
        setIssuedRevisions(equalSequenceAck,{{"codec",5}});
        auto full=ackReport({{"codec","hevc"}},{{"codec",4}});
        full["settingsUpdateRevision"]=10;
        equalSequenceAck.Enqueue(full);
        auto ack=ackReport(json::object(),{{"codec",5}});
        ack["settingsUpdateRevision"]=10;
        equalSequenceAck.Enqueue(ack);
        recheck(equalSequenceAck.m_queue.size()==1 &&
                equalSequenceAck.m_queue.front().value("settings",json::object()).value("codec","")=="hevc" &&
                equalSequenceAck.m_queue.front().at("ackPcRevisions").at("codec")==5 &&
                equalSequenceAck.m_queue.front().at("settingsUpdateRevision")==10,
                "equal-sequence ACK-only update was discarded instead of merging its newer ACK");
    }
    {
        ClientSession mixedSequenceAck;
        setIssuedRevisions(mixedSequenceAck,{{"codec",5}});
        mixedSequenceAck.Enqueue(ackReport({{"codec","hevc"}},{{"codec",4}},true));
        auto ack=ackReport(json::object(),{{"codec",5}});
        ack["settingsUpdateRevision"]=20;
        mixedSequenceAck.Enqueue(ack);
        recheck(mixedSequenceAck.m_queue.size()==1 &&
                mixedSequenceAck.m_queue.front().value("settings",json::object()).value("codec","")=="hevc" &&
                mixedSequenceAck.m_queue.front().at("ackPcRevisions").at("codec")==5 &&
                !mixedSequenceAck.m_queue.front().contains("settingsUpdateRevision"),
                "sequenced ACK-only update erased an unsequenced queued snapshot");
    }
    {
        ClientSession legacyAck;
        setIssuedRevisions(legacyAck,{{"codec",5}});
        auto full=ackReport({{"codec","hevc"}},{{"codec",4}});
        full["settingsUpdateRevision"]=10;
        legacyAck.Enqueue(full);
        legacyAck.Enqueue(ackReport(json::object(),{{"codec",5}},true));
        recheck(legacyAck.m_queue.size()==1 &&
                legacyAck.m_queue.front().value("settings",json::object()).value("codec","")=="hevc" &&
                legacyAck.m_queue.front().at("ackPcRevisions").at("codec")==5 &&
                legacyAck.m_queue.front().at("settingsUpdateRevision")==10,
                "legacy ACK-only update erased a sequenced queued snapshot");
    }
    {
        ClientSession queuedAck;
        setIssuedRevisions(queuedAck,{{"codec",5},{"desktopFps",5}});
        queuedAck.Enqueue(ackReport(json::object(),{{"codec",4}},true));
        auto ack=ackReport(json::object(),{{"desktopFps",5}});
        ack["settingsUpdateRevision"]=20;
        queuedAck.Enqueue(ack);
        recheck(queuedAck.m_queue.size()==1 &&
                queuedAck.m_queue.front().value("ackPcRevisions",json::object()).value("codec",0)==4 &&
                queuedAck.m_queue.front().value("ackPcRevisions",json::object()).value("desktopFps",0)==5,
                "sequenced ACK-only update replaced previously merged legacy ACKs");
    }
    {
        SettingsStore::Get().Update([](Settings& s) { s.l7Autoscale=true; });
        {
            ClientSession statsFoveated;
            statsFoveated.m_autoscale.forceChange=true;
            statsFoveated.HandleMessage({{"type",rc::msg::kStats},{"stats",{{"decodeMs",25}}}});
            std::lock_guard lock(statsFoveated.m_queueMutex);
            check(statsFoveated.m_queue.empty(),
                  "foveated VR stream must not rebuild on an autoscale ladder step");
        }
        ClientSession statsLock;
        // Default FakeVr config is foveated; zero it to exercise the ladder path.
        statsLock.m_vr->config.foveatedEyeWidth=0;
        statsLock.m_vr->config.foveatedEyeHeight=0;
        statsLock.m_autoscale.forceChange=true;
        std::atomic<bool> statsDone{false};
        std::thread statsWorker([&] {
            statsLock.HandleMessage({{"type",rc::msg::kStats},{"stats",{{"decodeMs",25}}}});
            statsDone=true;
        });
        const auto deadline=std::chrono::steady_clock::now()+2s;
        while(!statsDone && std::chrono::steady_clock::now()<deadline)
            std::this_thread::sleep_for(1ms);
        if(!statsDone) {
            std::fputs("FAIL: real kStats autoscale path deadlocked while enqueueing a profile rebuild\n",stderr);
            std::fflush(stderr);
            std::_Exit(70);
        }
        statsWorker.join();
        {
            std::lock_guard lock(statsLock.m_queueMutex);
            check(!statsLock.m_queue.empty(),"real kStats autoscale path did not enqueue a profile rebuild");
        }
    }
    {
        SettingsStore::Get().Update([](Settings& s) {
            s.l7Autoscale=false; s.encodeScalePct=100; s.qualityProfileCbr=true;
        });
        ClientSession cbrPersistence;
        rc::AutoTune::Config cfg;
        cfg.overNs=0; cfg.cooldownNs=0;
        cbrPersistence.m_autoTune.Configure(cfg);
        auto tick=[&] { cbrPersistence.HandleMessage({{"type",rc::msg::kStats},{"stats",json::object()}}); };
        const auto updatesBefore=SettingsStore::Get().updates;
        rcs::g_failSettingsWrite=true;
        tick(); tick();
        check(SettingsStore::Get().updates==updatesBefore+1,
              "real RunAutoTune did not attempt the failing CBR persistence boundary");
        check(SettingsStore::Get().Snapshot().qualityProfileCbr,
              "failed auto-CBR persistence retained the in-memory CBR change");
        {
            std::lock_guard lock(cbrPersistence.m_queueMutex);
            check(cbrPersistence.m_queue.empty(),"failed auto-CBR persistence queued a stream rebuild");
        }
        rcs::g_failSettingsWrite=false;
        tick(); tick();
        check(!SettingsStore::Get().Snapshot().qualityProfileCbr,
              "auto-CBR could not retry after persistence recovered");
        {
            std::lock_guard lock(cbrPersistence.m_queueMutex);
            check(cbrPersistence.m_queue.size()==2 &&
                  cbrPersistence.m_queue[0].at("type")=="_pushUi" &&
                  cbrPersistence.m_queue[1].at("type")=="_profile",
                  "successful real RunAutoTune CBR change did not enqueue UI sync and one rebuild");
        }
    }
    {
        SettingsStore::Get().Update([](Settings& s) {
            s.l7Autoscale=false; s.qualityProfileCbr=false; s.foveatedEncoding=false;
            s.externalEyeTracking=false;
        });
        ClientSession foveaUi;
        foveaUi.m_settings.gazeFoveation=true;
        foveaUi.m_vr->config.foveatedEyeWidth=0;
        foveaUi.m_vr->config.foveatedEyeHeight=0;
        foveaUi.m_vr->stats.mbps=52.3;
        foveaUi.m_vr->stats.bitrateKbps=98000;
        foveaUi.m_vr->stats.qp=23.8;
        rc::AutoTune::Config cfg;
        cfg.overNs=0; cfg.cooldownNs=0;
        foveaUi.m_autoTune.Configure(cfg);
        auto tick=[&] { foveaUi.HandleMessage({{"type",rc::msg::kStats},{"stats",json::object()}}); };
        tick(); tick();
        recheck(SettingsStore::Get().Snapshot().foveatedEncoding &&
                foveaUi.m_settings.gazeFoveation &&
                foveaUi.m_ownedSettings.at("gazeFoveation")==json(true),
                "real RunAutoTune FoveaOn did not persist and publish automatic foveation");
        {
            std::lock_guard lock(foveaUi.m_queueMutex);
            recheck(foveaUi.m_queue.size()==3 &&
                    foveaUi.m_queue[0].at("type")=="_serverInfo" &&
                    foveaUi.m_queue[1].at("type")=="_pushUi" &&
                    foveaUi.m_queue[2].at("type")=="_profile",
                    "real RunAutoTune FoveaOn did not enqueue headset sync, UI sync and rebuild");
        }
        const auto pushesBefore=App::Get().pushUiCalls;
        std::lock_guard sessionLock(foveaUi.m_mutex);
        foveaUi.HandleMessage({{"type","_pushUi"}});
        recheck(App::Get().pushUiCalls==pushesBefore+1,
                "queued automatic UI update did not call PushUi outside the session mutex");
    }
    {
        SettingsStore::Get().Update([](Settings& s) {
            s.l7Autoscale=false; s.qualityProfileCbr=false; s.foveatedEncoding=false;
            s.externalEyeTracking=false;
        });
        ClientSession foveaPersistence;
        foveaPersistence.m_settings.gazeFoveation=true;
        foveaPersistence.m_vr->config.foveatedEyeWidth=0;
        foveaPersistence.m_vr->config.foveatedEyeHeight=0;
        foveaPersistence.m_vr->stats.mbps=52.3;
        foveaPersistence.m_vr->stats.bitrateKbps=98000;
        foveaPersistence.m_vr->stats.qp=23.8;
        rc::AutoTune::Config cfg;
        cfg.overNs=0; cfg.cooldownNs=0;
        foveaPersistence.m_autoTune.Configure(cfg);
        auto tick=[&] { foveaPersistence.HandleMessage({{"type",rc::msg::kStats},{"stats",json::object()}}); };
        const auto updatesBefore=SettingsStore::Get().updates;
        const auto ownedBefore=foveaPersistence.m_ownedSettings;
        rcs::g_failSettingsWrite=true;
        tick(); tick();
        check(SettingsStore::Get().updates==updatesBefore+1,
              "real RunAutoTune did not attempt the failing automatic-foveation persistence boundary");
        recheck(!SettingsStore::Get().Snapshot().foveatedEncoding &&
                foveaPersistence.m_ownedSettings==ownedBefore,
                "failed auto-foveation persistence leaked ownership or settings changes");
        {
            std::lock_guard lock(foveaPersistence.m_queueMutex);
            check(foveaPersistence.m_queue.empty() &&
                  foveaPersistence.m_vr->config.foveatedEyeWidth==0,
                  "failed auto-foveation persistence queued headset sync or rebuild");
        }
        rcs::g_failSettingsWrite=false;
        tick(); tick();
        check(SettingsStore::Get().Snapshot().foveatedEncoding &&
              foveaPersistence.m_ownedSettings.at("gazeFoveation")==json(true),
              "auto-foveation could not retry after persistence recovered");
    }
    // Track C: BuildAutoTuneInput live foveaPossible truth table (pure function).
    {
        Settings pc{};
        pc.streamProfile=2;
        pc.qualityProfileCbr=true;
        pc.externalEyeTracking=true;
        ClientStreamSettings st{};
        st.gazeFoveation=true;
        st.eyesTracked=true;
        VrStreamConfig built{};
        built.foveatedEyeWidth=0; built.foveatedEyeHeight=0;

        const auto builtin3Arg = BuildAutoTuneInput(pc,st,built);
        recheck(builtin3Arg.foveaPossible,
                "BuildAutoTuneInput 3-arg default externalEyesActive=false dropped built-in eyes foveaPossible");
        recheck(builtin3Arg.cbrOn && !builtin3Arg.foveaOn && builtin3Arg.profileId==2,
                "BuildAutoTuneInput changed cbrOn/foveaOn/profileId in 3-arg call");
        recheck(BuildAutoTuneInput(pc,st,built,false).foveaPossible,
                "BuildAutoTuneInput dropped foveaPossible for eyesTracked=true + stale external (active=false)");

        st.eyesTracked=false;
        recheck(!BuildAutoTuneInput(pc,st,built,false).foveaPossible,
                "BuildAutoTuneInput enabled foveaPossible from externalEyeTracking permission without live external gaze");
        recheck(BuildAutoTuneInput(pc,st,built,true).foveaPossible,
                "BuildAutoTuneInput rejected live external gaze when externalEyeTracking=true and eyesTracked=false");

        pc.externalEyeTracking=false;
        recheck(!BuildAutoTuneInput(pc,st,built,true).foveaPossible,
                "BuildAutoTuneInput enabled foveaPossible from live external gaze when externalEyeTracking=false");

        pc.externalEyeTracking=true;
        st.gazeFoveation=false;
        recheck(!BuildAutoTuneInput(pc,st,built,true).foveaPossible,
                "BuildAutoTuneInput ignored gazeFoveation=false for live external gaze");
        st.gazeFoveation=false;
        st.eyesTracked=true;
        recheck(!BuildAutoTuneInput(pc,st,built,false).foveaPossible,
                "BuildAutoTuneInput ignored gazeFoveation=false for built-in eyes");

        st.gazeFoveation=true; st.eyesTracked=false;
        pc.qualityProfileCbr=false;
        built.foveatedEyeWidth=100; built.foveatedEyeHeight=100;
        const auto squeezed = BuildAutoTuneInput(pc,st,built,true);
        recheck(squeezed.foveaOn && !squeezed.cbrOn && squeezed.profileId==2 && squeezed.foveaPossible,
                "BuildAutoTuneInput foveaOn/cbrOn/profileId/foveaPossible diverged on squeezed stream");
    }
    // Track C: real RunAutoTune FoveaOn gated by live external gaze (m_lastExternalGazeNs).
    const auto resetLiveFoveaStore = [](bool externalAllowed) {
        SettingsStore::Get().Update([&](Settings& s) {
            s.l7Autoscale=false; s.encodeScalePct=100; s.qualityProfileCbr=false;
            s.foveatedEncoding=false; s.externalEyeTracking=externalAllowed;
        });
    };
    const auto setupLiveFoveaPressure = [](ClientSession& s, bool builtinEyes) {
        s.m_settings.gazeFoveation=true;
        s.m_settings.eyesTracked=builtinEyes;
        s.m_vr->config.foveatedEyeWidth=0;
        s.m_vr->config.foveatedEyeHeight=0;
        s.m_vr->stats.mbps=52.3;
        s.m_vr->stats.bitrateKbps=98000;
        s.m_vr->stats.qp=23.8;
        s.m_vr->stats.lastFrameNs=rc::NowNs();
        s.m_vr->stats.lastFeedbackNs=rc::NowNs();
        rc::AutoTune::Config cfg;
        cfg.overNs=0; cfg.cooldownNs=0;
        s.m_autoTune.Configure(cfg);
    };
    {
        resetLiveFoveaStore(true);
        ClientSession staleExt;
        staleExt.m_lastExternalGazeNs.store(0, std::memory_order_relaxed);
        setupLiveFoveaPressure(staleExt, false);
        staleExt.HandleMessage({{"type",rc::msg::kStats},{"stats",json::object()}});
        staleExt.HandleMessage({{"type",rc::msg::kStats},{"stats",json::object()}});
        recheck(!SettingsStore::Get().Snapshot().foveatedEncoding &&
                staleExt.m_ownedSettings.count("gazeFoveation")==0,
                "RunAutoTune enabled FoveaOn for eyesTracked=false with stale m_lastExternalGazeNs=0 and externalEyeTracking=true");
        std::lock_guard lock(staleExt.m_queueMutex);
        recheck(staleExt.m_queue.empty(),
                "RunAutoTune queued sync/rebuild for stale external gaze with eyesTracked=false");
    }
    {
        resetLiveFoveaStore(true);
        ClientSession freshExt;
        freshExt.m_externalEyeAllowed.store(true, std::memory_order_relaxed);
        freshExt.m_lastExternalGazeNs.store(rc::NowNs(), std::memory_order_relaxed);
        setupLiveFoveaPressure(freshExt, false);
        freshExt.HandleMessage({{"type",rc::msg::kStats},{"stats",json::object()}});
        freshExt.HandleMessage({{"type",rc::msg::kStats},{"stats",json::object()}});
        recheck(SettingsStore::Get().Snapshot().foveatedEncoding &&
                freshExt.m_settings.gazeFoveation &&
                freshExt.m_ownedSettings.count("gazeFoveation")==1 &&
                freshExt.m_ownedSettings.at("gazeFoveation")==json(true),
                "RunAutoTune did not enable FoveaOn for fresh external gaze with eyesTracked=false");
        std::lock_guard lock(freshExt.m_queueMutex);
        recheck(freshExt.m_queue.size()==3 &&
                freshExt.m_queue[0].at("type")=="_serverInfo" &&
                freshExt.m_queue[1].at("type")=="_pushUi" &&
                freshExt.m_queue[2].at("type")=="_profile",
                "RunAutoTune fresh external FoveaOn did not enqueue serverInfo, UI sync and one rebuild");
    }
    {
        resetLiveFoveaStore(true);
        ClientSession expiredExt;
        expiredExt.m_lastExternalGazeNs.store(rc::NowNs() - 2'000'000'000LL, std::memory_order_relaxed);
        setupLiveFoveaPressure(expiredExt, false);
        expiredExt.HandleMessage({{"type",rc::msg::kStats},{"stats",json::object()}});
        expiredExt.HandleMessage({{"type",rc::msg::kStats},{"stats",json::object()}});
        recheck(!SettingsStore::Get().Snapshot().foveatedEncoding &&
                expiredExt.m_ownedSettings.count("gazeFoveation")==0,
                "RunAutoTune enabled FoveaOn from expired (>1500 ms) external gaze with eyesTracked=false");
        std::lock_guard lock(expiredExt.m_queueMutex);
        recheck(expiredExt.m_queue.empty(),
                "RunAutoTune queued sync/rebuild for expired external gaze with eyesTracked=false");
    }
    {
        resetLiveFoveaStore(true);
        ClientSession builtinEyes;
        builtinEyes.m_lastExternalGazeNs.store(0, std::memory_order_relaxed);
        setupLiveFoveaPressure(builtinEyes, true);
        builtinEyes.HandleMessage({{"type",rc::msg::kStats},{"stats",json::object()}});
        builtinEyes.HandleMessage({{"type",rc::msg::kStats},{"stats",json::object()}});
        recheck(SettingsStore::Get().Snapshot().foveatedEncoding &&
                builtinEyes.m_ownedSettings.count("gazeFoveation")==1 &&
                builtinEyes.m_ownedSettings.at("gazeFoveation")==json(true),
                "RunAutoTune suppressed built-in eyes FoveaOn when external gaze was stale and externalEyeTracking=true");
        Settings pc = SettingsStore::Get().Snapshot();
        ClientStreamSettings st = builtinEyes.m_settings;
        st.eyesTracked=true;
        VrStreamConfig unsqueezed{};
        unsqueezed.foveatedEyeWidth=0; unsqueezed.foveatedEyeHeight=0;
        recheck(BuildAutoTuneInput(pc,st,unsqueezed,false).foveaPossible,
                "BuildAutoTuneInput dropped foveaPossible for eyesTracked=true + externalEyeTracking=true + externalEyesActive=false");
    }
    {
        SettingsStore::Get().Update([](Settings& s) { s.externalEyeTracking=false; });
        ClientSession eyePerm;
        eyePerm.m_externalEyeAllowed.store(false, std::memory_order_relaxed);
        SettingsStore::Get().Update([](Settings& s) { s.externalEyeTracking=true; });
        eyePerm.OnSettingsChanged(json{{"externalEyeTracking",true}});
        recheck(eyePerm.m_externalEyeAllowed.load(std::memory_order_relaxed),
                "OnSettingsChanged(externalEyeTracking) did not mirror m_externalEyeAllowed=true");
        SettingsStore::Get().Update([](Settings& s) { s.externalEyeTracking=false; });
        eyePerm.OnSettingsChanged(json{{"externalEyeTracking",false}});
        recheck(!eyePerm.m_externalEyeAllowed.load(std::memory_order_relaxed),
                "OnSettingsChanged(externalEyeTracking) did not mirror m_externalEyeAllowed=false");
    }
    SettingsStore::Get().Update([](Settings& s) {
        s.l7Autoscale=false; s.qualityProfileCbr=false; s.foveatedEncoding=false;
        s.externalEyeTracking=false;
    });
    rcs::g_failSettingsWrite=false;
    if(!recheckFailures.empty()) {
        for(const auto& failure:recheckFailures) std::fprintf(stderr,"FAIL: %s\n",failure.c_str());
        return 1;
    }
    json result={{"kind","production-method CPU harness; streams stubbed; SettingsStore file boundary stubbed"},{"baselineVrRestarts",baseline.vrRestarts.load()},
        {"burstVrRestarts",burst.vrRestarts.load()},{"burstDesktopRestarts",burst.desktopRestarts.load()},
        {"clicks",20},{"burstMs",std::chrono::duration_cast<std::chrono::milliseconds>(last-start).count()},
        {"drainCheckMs",std::chrono::duration_cast<std::chrono::milliseconds>(drain-last).count()},
        {"alternatingRounds",40},{"concurrentSaveReport","PASS"},{"r4StatusOwnership","PASS"},{"round7StaticGuards","PASS"},{"pendingAfter200Edits",3},
        {"reviewerAckEnvelope","PASS"},{"reviewerOwnerMigration","PASS"},{"reviewerLegacyEpoch","PASS"},
        {"reviewerMalformedValues","PASS"},{"reviewerAutoFoveationState","PASS"},{"reviewerSerializedRevisions","PASS"},
        {"reviewerMalformedAck","PASS"},{"reviewerHeadsetLocalEdit","PASS"},{"reviewerAtomicAutoFoveation","PASS"},
        {"reviewerFutureAckSequence","PASS"},{"reviewerPersistenceRollback","PASS"},{"reviewerAliasBehavior","PASS"},
        {"reviewerAtomicLegacyMerge","PASS"},{"reviewerWholePacketRevisions","PASS"},
        {"reviewerRevisionBounds","PASS"},{"reviewerAliasNormalization","PASS"},{"reviewerRevisionInjection","PASS"},
        {"reviewerReloadMetadata","PASS"},{"reviewerMalformedPcValues","PASS"},{"reviewerUiExhaustion","PASS"},
        {"reviewerReconnectHeadsetRevision","PASS"},{"reviewerAckOnlyCoalescing","PASS"},
        {"reviewerMixedAckFields","PASS"},{"reviewerRejectedClientInfo","PASS"},
        {"reviewerSequencedValueValidation","PASS"},{"reviewerRealStatsAutoTune","PASS"},
        {"reviewerCbrPersistenceRetry","PASS"},{"reviewerFreshHeadsetEmptyAck","PASS"},
        {"reviewerAutoFoveationQueueSync","PASS"},{"status","PASS"}};
    std::puts(result.dump(2).c_str());
    return 0;
} catch(const std::exception& e) { std::fprintf(stderr,"FAIL: %s\n",e.what()); return 1; }
}
'''


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    args.out = args.out.resolve()
    args.out.mkdir(parents=True, exist_ok=True)
    try:
        baseline = subprocess.check_output(["git", "-C", str(REPO), "show", "636f9a4:pc/streamer/src/session/client_session.cpp"], encoding="utf-8", stderr=subprocess.DEVNULL)
        assert 'if (type == "_profile") return RestartVideoForProfile();' in baseline
    except (subprocess.CalledProcessError, FileNotFoundError):
        print("SKIP: historical baseline 636f9a4 unavailable; current-source regressions still run")
    methods = ["void ClientSession::Enqueue(", "void ClientSession::EnqueueLocked(",
               "void ClientSession::ScheduleVideoRestart(",
               "void ClientSession::WorkerLoop(", "bool ClientSession::ApplyClientInfo(",
               "void ClientSession::LoadPersistedPcOwnership(",
               "bool ClientSession::EnableAutoFoveationLocked(",
               "bool ClientSession::AdoptHeadsetOwnedSettings(",
               "bool ClientSession::AdoptHeadsetOwnedSettingsLocked(", "void ClientSession::OwnSyncedSettings(",
               "json ClientSession::SyncedSettingsForUi(", "json ClientSession::OwnedSettingsJson(",
               "json ClientSession::StatusJson(",
               "void ClientSession::OnSettingsChanged(",
               "int ClientSession::EffectiveProfileLocked(", "void ClientSession::RunAutoTune(",
               "void ClientSession::OnStreamProfileChanged(", "void ClientSession::RestartVideoForProfile("]
    app = (REPO / "pc/streamer/src/app.cpp").read_text(encoding="utf-8")
    settings = (REPO / "pc/streamer/src/settings.h").read_text(encoding="utf-8")
    effects = block(app, "std::string App::ApplySettingSideEffects(")
    expression = re.search(r'if \((changed\.contains\("streamProfile"\).*?)\)\s*session->OnStreamProfileChanged\(\);', effects, re.S)[1]
    declared = settings.split("// Video", 1)[1].split("// Audio", 1)[0]
    keys = set(re.findall(r'^\s*(?:bool|int|float|std::string)\s+(\w+)\s*=', declared, re.M))
    assert set(re.findall(r'changed\.contains\("(\w+)"\)', expression)) == keys
    assert effects.count("session->OnStreamProfileChanged();") == 1
    assert not re.search(r'\b(?:StartVr|StartDesktop|RestartVr|RunAsync)\s*\(', effects)
    assert '"settings", SettingsForUi()' in block(app, "json App::StateJson()")
    set_settings = block(app, 'if (type == "setSettings")')
    assert '"settings", SettingsForUi()' in set_settings
    assert "changes = NormalizePcSettingsChanges(m.value(\"settings\", json::object()));" in set_settings
    assert "ApplySettingSideEffects(changes);" in set_settings
    assert "ApplyPcSettingsEdit(s, changes);" in set_settings
    assert "session->OwnSyncedSettings(changes);" in set_settings
    assert "catch (const std::exception& e)" in set_settings
    assert set_settings.index("catch (const std::exception& e)") < set_settings.index("ApplySettingSideEffects(changes);")
    constructor = block(CPP, "ClientSession::ClientSession(")
    assert constructor.index("LoadPersistedPcOwnership();") < constructor.index("ApplyClientInfo(initialInfo);")
    persisted_load = block(CPP, "void ClientSession::LoadPersistedPcOwnership(")
    assert persisted_load.index("m_settings.codec = pc.codec;") < persisted_load.index('owner->second != "pc") continue;')
    assert '{"syncedSettingOwners", syncedSettingOwners}' in block(SETTINGS_CPP, "json Settings::ToJson(")
    assert 'j["syncedSettingRevisions"] = syncedSettingRevisions;' in block(SETTINGS_CPP, "json Settings::ToJson(")
    assert '{"syncedSettingsRevision", syncedSettingsRevision}' in block(SETTINGS_CPP, "json Settings::ToJson(")
    load_settings = block(SETTINGS_CPP, "void SettingsStore::Load(")
    assert load_settings.index("ownersIncomplete =") < load_settings.index("MigrateSyncedSettingOwners(m_settings);")
    assert "bool dirty = ownersIncomplete || revisionsIncomplete || globalRevisionIncomplete;" in load_settings
    update_settings = block(SETTINGS_CPP, "bool SettingsStore::Update(")
    assert "if (!SaveLocked())" in update_settings
    assert "m_settings = std::move(before);" in update_settings
    assert "return false;" in update_settings
    assert "throw std::runtime_error(\"Failed to save settings\");" in set_settings
    assert "throw std::runtime_error(\"Failed to save settings\");" in block(CPP, "void ClientSession::OwnSyncedSettings(")
    connect = block(block(CPP, "void ClientSession::HandleMessage("), "if (type == rc::msg::kClientInfo)")
    assert connect.index("if (!ApplyClientInfo(m)) return;") < connect.index("StartVr();")
    assert "AdoptHeadsetOwnedSettings();" not in connect
    # Privacy contract: the headset's log view must omit secrets/personal fields, and
    # every omitted key must really exist in its ToJson (a typo would silently leak).
    hmd_settings = (REPO / "headset/app/src/main/cpp/app/settings.cpp").read_text(encoding="utf-8")
    hmd_app = HEADSET_CPP
    audio_header = (REPO / "headset/app/src/main/cpp/media/audio.h").read_text(encoding="utf-8")
    audio_cpp = (REPO / "headset/app/src/main/cpp/media/audio.cpp").read_text(encoding="utf-8")
    assert "bool Running() const;" in audio_header
    assert audio_cpp.count("bool AudioPlayer::Running() const {") == 2
    apply_pc = block(hmd_app, "bool App::ApplyPcSettings(")
    audio_runtime = block(hmd_app, "void App::ApplyAudioRuntimeFromSettings(")
    local_stream = block(hmd_app, "void App::ApplyStreamSettings(")
    assert apply_pc.index("if (!SaveSettings())") < apply_pc.index("ApplyAudioRuntimeFromSettings();")
    assert "if (!SaveSettings())" in local_stream
    assert local_stream.index("if (!SaveSettings())") < local_stream.index("VideoDecoder::SetCompatPlain")
    assert "m_settings = m_lastSavedSettings;" in local_stream
    assert "SendControl" not in audio_runtime and "kUpdateSettings" not in audio_runtime
    assert "m_audio.Running()" in audio_runtime and "m_mic.Running()" in audio_runtime
    assert hmd_app.count("ApplyAudioRuntimeFromSettings();") == 4
    omit_match = re.search(r"for \(const char\* omit : \{([^}]*)\}\)", hmd_app)
    assert omit_match, "HeadsetSettingsForLog omit list not found in app.cpp"
    omitted = set(re.findall(r'"(\w+)"', omit_match[1]))
    stream_settings = block(hmd_app, "json App::StreamSettingsForPc()")
    settings_update = block(hmd_app, "json App::SettingsUpdateForPc()")
    assert 'ackPcRevisions' not in stream_settings
    assert '{"ackPcRevisions", m_appliedPcRevisions}' in settings_update
    assert 'message["settingsUpdateRevision"] = m_settingsUpdateRevision;' in settings_update
    assert "localEditedKeys" not in settings_update
    assert hmd_app.count("if (m_settingsUpdateRevision < UINT64_MAX - 1) ++m_settingsUpdateRevision;") == 2
    assert "MarkLocalSyncedSettings();" in local_stream
    assert "incoming <= local->second" in apply_pc
    assert "incoming < applied->second" in apply_pc
    assert "rev != effectiveRevisions.end()" in apply_pc
    assert 'if (!revisions->is_object()) return false;' in apply_pc
    assert 'if (!validRevision) return false;' in apply_pc
    assert "m_localEditPcRevisions.erase(local);" in apply_pc
    assert 'info["ackPcRevisions"] = m_appliedPcRevisions;' in hmd_app
    assert hmd_app.count("SendControl(SettingsUpdateForPc());") == 4
    assert 'm_client.SendControl({{"type", rc::msg::kUpdateSettings}' not in hmd_app
    assert 'applied = std::max(applied, incoming);' in apply_pc
    assert hmd_app.count("m_appliedPcRevisions.clear();") == 1
    reconnect_sync = block(hmd_app, "bool App::PrepareSettingsSyncForPc(")
    restore_sync = block(hmd_app, "void App::RestoreSettingsSyncState(")
    save_settings = block(hmd_app, "bool App::SaveSettings(")
    assert "if (!m_settings.Save(m_settingsPath))" in save_settings
    assert "m_settings = m_lastSavedSettings;" in save_settings
    assert "if (serverId == m_settingsSyncPcId && !mutateSettings) return true;" in reconnect_sync
    assert "m_localEditPcRevisions.clear();" in reconnect_sync
    assert "if (!SaveSettings())" in reconnect_sync
    assert "auto previousPcId = m_settingsSyncPcId;" in reconnect_sync
    assert "auto previousApplied = m_appliedPcRevisions;" in reconnect_sync
    assert "auto previousLocal = m_localEditPcRevisions;" in reconnect_sync
    assert "m_settingsSyncPcId = std::move(previousPcId);" in reconnect_sync
    assert "m_appliedPcRevisions = std::move(previousApplied);" in reconnect_sync
    assert "m_localEditPcRevisions = std::move(previousLocal);" in reconnect_sync
    assert "m_settingsUpdateRevision = previousRevision;" in reconnect_sync
    assert "RestoreSettingsSyncState();" in block(hmd_app, "void App::Init(")
    assert "m_appliedPcRevisions = m_settings.appliedPcRevisions;" in restore_sync
    assert "m_localEditPcRevisions = m_settings.localEditPcRevisions;" in restore_sync
    assert "m_settings.appliedPcRevisions = m_appliedPcRevisions;" in save_settings
    assert "m_settings.localEditPcRevisions = m_localEditPcRevisions;" in save_settings
    assert '{"settingsSyncPcId", settingsSyncPcId}' in hmd_settings
    assert '{"appliedPcRevisions", appliedPcRevisions}' in hmd_settings
    assert '{"localEditPcRevisions", localEditPcRevisions}' in hmd_settings
    assert hmd_app.count("PrepareSettingsSyncForPc(") == 5
    lan_connect = block(hmd_app, "void App::ConnectLan(")
    assert "if (!PrepareSettingsSyncForPc(pc.serverId," in lan_connect
    assert lan_connect.index("PrepareSettingsSyncForPc(pc.serverId,") < lan_connect.index("m_haveLast = true;")
    assert lan_connect.index("PrepareSettingsSyncForPc(pc.serverId,") < lan_connect.index("m_client.Connect(")
    cloud_connect = block(hmd_app, "void App::ConnectCloud(")
    assert "if (!PrepareSettingsSyncForPc(serverId," in cloud_connect
    assert cloud_connect.index("PrepareSettingsSyncForPc(serverId,") < cloud_connect.index("m_haveLast = true;")
    assert cloud_connect.index("PrepareSettingsSyncForPc(serverId,") < cloud_connect.index("EnterMode(Mode::Connecting)")
    assert cloud_connect.index("PrepareSettingsSyncForPc(serverId,") < cloud_connect.index("m_cloud.Connect(")
    cloud_target = block(hmd_app, '} else if (type == "_cloudTarget") {')
    assert "if (!PrepareSettingsSyncForPc(" in cloud_target
    assert cloud_target.index("PrepareSettingsSyncForPc(") < cloud_target.index("m_client.Connect(")
    server_info = block(hmd_app, "} else if (type == rc::msg::kServerInfo) {")
    assert "if (!ApplyServerInfo(m)) return;" in server_info
    applied_server_info = block(hmd_app, "bool App::ApplyServerInfo(")
    assert "!PrepareSettingsSyncForPc(" in applied_server_info
    assert "return ApplyPcSettings(m, false);" in applied_server_info
    assert "if (!persist) return true;" in apply_pc
    assert applied_server_info.index("if (!PrepareSettingsSyncForPc(") < applied_server_info.index("m_serverInfo = m;")
    assert applied_server_info.index("if (!PrepareSettingsSyncForPc(") < applied_server_info.index("SetDiagnosis(")
    assert applied_server_info.index("if (!PrepareSettingsSyncForPc(") < applied_server_info.index("m_hmdLogNextPumpNs =")
    assert 'const std::string serverId = pc.id;' in cloud_connect
    assert '[this, serverId, generation]' in cloud_connect
    assert 'if (generation != m_cloudConnectionGeneration) {\n            wipeTarget();\n            return;\n        }' in cloud_connect
    assert 'auto wipeTarget = [&target] {' in cloud_connect
    assert cloud_connect.count('wipeTarget();') == 3, 'S5-05: stale-gen, !ok and queued-json exits must all wipe'
    assert 'auto wipeLocalTarget = [&t] {' in cloud_target
    assert cloud_target.count('wipeLocalTarget();') == 2, 'S5-05: reject path and post-Connect must both wipe'
    assert 'ScopeGuard targetGuard{wipeTarget};' in cloud_connect, 'S5-05: RAII guard must cover exception exits in ConnectCloud callback'
    assert 'ScopeGuard localTargetGuard{wipeLocalTarget};' in cloud_target, 'S5-05: RAII guard must cover exception exits in _cloudTarget handling'
    assert 'desktopStreams = nullptr' not in hmd_app, 'P2-6: desktop-stream helpers must not hide a nullable default'
    assert 'JsonString(m, "type") == "_cloudTarget"' in hmd_app, 'S5-05: queued json secret/token wipe after handle'
    assert '{"generation", generation}' in cloud_connect
    assert '{"serverId", serverId}' in cloud_connect
    connect_failed = block(hmd_app, '} else if (type == "_connectFailed") {')
    assert 'm["generation"].get<uint64_t>() != m_cloudConnectionGeneration' in connect_failed
    assert 'm["generation"].get<uint64_t>() != m_cloudConnectionGeneration' in cloud_target
    assert 'if (diagnosis != m.end() && !diagnosis->is_string()) return false;' in applied_server_info
    assert '(!serverId->is_string() || serverId->get<std::string>().empty())' in applied_server_info
    assert applied_server_info.index("diagnosis->is_string()") < applied_server_info.index("if (!PrepareSettingsSyncForPc(")
    assert "PC settings load-time repairs could not be saved" in SETTINGS_CPP
    assert {"deviceSecret", "cloudRefreshToken", "cloudUserName", "lastPc", "lastPcAddress",
            "manualPc", "cloudServer", "vrMenuHints", "keyboard"} <= omitted
    for key in omitted:
        assert '{"%s"' % key in hmd_settings, f"omitted key {key} missing from HeadsetSettings::ToJson"
    config_header = (REPO / "pc/streamer/src/stream/stream_config.h").read_text(encoding="utf-8")
    assert config_header.count("cfg.profile = rc::ProfileFromId(pc.streamProfile);") == 2
    for method, builder in (("void ClientSession::StartVr()", "BuildVrStreamConfigGuarded(eff,"),
                            ("void ClientSession::StartDesktop(", "BuildDesktopStreamConfig(eff,")):
        body = block(CPP, method)
        assert "const Settings eff = EffectiveSettings(pc);" in body
        assert builder in body
        assert "cfg.adaptive = slowPath || (st.adaptiveBitrate && pc.adaptiveBitrate)" in config_header
        assert f"m_restart{'Vr' if 'StartVr' in method else 'Desktop'} = false;" in body
    auto_tune = block(CPP, "void ClientSession::RunAutoTune(")
    assert "sig.decodeMs = vs.clientDecodeMs;" in auto_tune
    assert "sig.lastFrameNs = vs.lastFrameNs;" in auto_tune
    assert "sig.lastFeedbackNs = vs.lastFeedbackNs;" in auto_tune
    assert "sig.streamActive = m_vr && m_vr->Running() && !m_vr->Paused();" in auto_tune
    assert "m_autoTune.UpdateWithEvidence(sig, in, now)" in auto_tune
    assert "if (!sig.streamActive || !rc::HasFreshSignals(sig, now)) return;" in auto_tune
    assert "m_lastExternalGazeNs.load(std::memory_order_relaxed)" in auto_tune
    assert "1'500'000'000LL" in auto_tune
    assert "BuildAutoTuneInput(eff, st, m_vr ? m_vr->Config() : VrStreamConfig{}, externalLive)" in auto_tune
    assert auto_tune.count("const int64_t now = rc::NowNs();") == 1
    assert auto_tune.index("const int64_t now = rc::NowNs();") < auto_tune.index("BuildAutoTuneInput(")
    auto_tune_fn = block(config_header, "inline rc::AutoTuneInput BuildAutoTuneInput(")
    assert "bool externalEyesActive = false" in auto_tune_fn
    assert "in.foveaPossible = st.gazeFoveation && (st.eyesTracked || (pc.externalEyeTracking && externalEyesActive));" in auto_tune_fn
    apply_info = block(CPP, "bool ClientSession::ApplyClientInfo(")
    assert 'IntField(s, "streamProfile"' not in apply_info
    assert 'std::string(key) == rc::synced::kStreamProfile || !s.contains(key)' in apply_info
    assert 'for (const char* key : kSessionSyncedKeys)' in apply_info
    assert 'hasAck ? "ackPcRevisions" : "_pcRevisions"' in apply_info
    assert 'localEdited.count(key)' not in apply_info
    assert 'settingsUpdateRevision > m_headsetSettingsUpdateRevision' in apply_info
    assert 'm_headsetSettingsUpdateRevision = settingsUpdateRevision;' in apply_info
    assert 'ReadPcRevision(*rev, theirs)' in apply_info
    envelope_validator = block(CPP, "bool ValidSettingsUpdateEnvelope(")
    assert 'if (!revisions->is_object()) return false;' in envelope_validator
    assert 'if (!ReadPcRevision(rev.value(), parsed)) return false;' in envelope_validator
    assert 'if (value != settings->end() && !ValidSyncedSettingValue(key, *value)) return false;' in envelope_validator
    assert 'if (parsed > upperBound) return false;' in envelope_validator
    assert 'if (!ValidSettingsUpdateEnvelope(m, m_pcKeyRevisions)) return false;' in apply_info
    assert apply_info.index("if (!AdoptHeadsetOwnedSettingsLocked(settings, owned)) return false;") < apply_info.index("m_settings = std::move(settings);")
    assert apply_info.index("m_settings = std::move(settings);") < apply_info.index("SendControl(")
    assert 'const auto issuedIt = m_pcKeyRevisions.find(key);' in apply_info
    assert 'const uint64_t pcIssued = issuedIt == m_pcKeyRevisions.end() ? 0 : issuedIt->second;' in apply_info
    assert 'if (!valid || theirs > pcIssued || (m_ownedSettings.count(key) > 0 && theirs < pcIssued))' in apply_info
    assert 'm_pcKeyRevisions[' not in apply_info
    revision_parser = block(CPP, "bool ReadPcRevision(")
    assert 'return revision < UINT64_MAX;' in revision_parser
    enqueue = block(CPP, "void ClientSession::EnqueueLocked(")
    assert 'if (type == rc::msg::kUpdateSettings && !ValidSettingsUpdateEnvelope(message, m_pcKeyRevisions)) return;' in enqueue
    assert 'type == "_pushUi"' in enqueue
    send_server = block(CPP, "void ClientSession::SendServerInfo(")
    assert "OwnedSettingsJson(&pcRevisions)" in send_server
    assert '{"pcRevisions", std::move(pcRevisions)}' in send_server
    status = block(CPP, "json ClientSession::StatusJson(")
    assert 'j["headsetOwnsFoveaSize"] = !m_ownedSettings.count("foveaSize");' in status
    assert 'j["headsetOwnsFoveaPeriphery"] = !m_ownedSettings.count("foveaPeriphery");' in status
    assert 'j["headsetFoveaEffective"] = m_vr &&' in status
    on_control = block(CPP, "void ClientSession::OnControl(")
    assert "m_pcKeyRevisions" not in on_control
    assert "Enqueue(std::move(m));" in on_control
    own = block(CPP, "void ClientSession::OwnSyncedSettings(")
    # Task 4.2c: the session synced set (kSessionSyncedKeys) dropped kStreamProfile
    # entirely, so the per-key skip shrank to the plain contains guard.
    assert 'for (const char* key : kSessionSyncedKeys)' in own
    assert 'ApplyPcSettingsEdit(s, normalized);' in own
    assert 'NormalizePcSettingsChanges(changed)' in own
    assert 'if (!normalized.contains(key)) continue;' in own
    assert 'm_pcKeyRevisions.erase(rc::synced::kStreamProfile);' not in own
    update = block(CPP, "void ClientSession::HandleMessage(")
    assert "profileChanged" not in update
    push_ui = block(update, 'if (type == "_pushUi")')
    assert "App::Get().PushUi(App::Get().StateJson());" in push_ui
    assert update.index('if (type == "_pushUi")') < update.index("if (type == rc::msg::kClientInfo)")
    sender = (REPO / "pc/streamer/src/stream/video_sender.cpp").read_text(encoding="utf-8")
    send = block(sender, "bool VideoSender::Send(")
    assert send.index("m_packetizer.SendFrame(") < send.index("m_lastFrameNs.store(")
    assert "m_lastFrameNs.store(now, std::memory_order_release)" in send
    feedback = block(sender, "void VideoSender::OnFeedback(")
    assert feedback.index("const bool measured = fb.queueDelayMs >= 0;") < feedback.index("m_lastFeedbackNs.store(")
    assert "StepQueueBaselineMs(m_queueBaselineMs, q, baselineDtSec)" in feedback
    assert "UpdateLossAvg(prevLoss, total, fb.fragmentsLost, fb.framesLost, lossDtSec)" in feedback
    assert "AdvanceLossClock(m_lossClock, total > 0 || fb.framesLost > 0, now)" in feedback
    assert "NextAdaptiveCeilingFound(m_adaptiveCeilingFound, res.action, guardActive, brakeActive, brake.released)" in feedback
    assert feedback.index("m_lossAvg.store(") < feedback.index("m_lastFeedbackNs.store(")
    assert "m_lastFeedbackNs.store(now, std::memory_order_release)" in feedback
    set_max = block(sender, "void VideoSender::SetMaxBitrate(")
    assert "if (m_adaptive && kbps > oldMax)" in set_max
    assert "ApplyAdaptiveCeilingRiseConfig(cfg, false);" in set_max
    assert "struct StageLatencyMs {" in block(VIDEO_SENDER_HEADER, "struct VideoSenderStats {")
    stats = block(sender, "VideoSenderStats VideoSender::Stats(")
    assert "m_lastFrameNs.load(std::memory_order_acquire)" in stats
    assert "m_lastFeedbackNs.load(std::memory_order_acquire)" in stats
    vr_header = (REPO / "pc/streamer/src/stream/vr_stream.h").read_text(encoding="utf-8")
    apply_rung = block(vr_header, "void ApplyProfileRung(")
    assert "m_liveProfile.store(" in apply_rung
    assert "m_pendingMinQp" not in vr_header
    vr = (REPO / "pc/streamer/src/stream/vr_stream.cpp").read_text(encoding="utf-8")
    encoder_loop = block(vr, "void VrStream::RunEncoder(")
    assert "m_liveProfile(int(config.profile))" in vr
    assert "rc::ProfileFromId(m_liveProfile.load(std::memory_order_relaxed))" in encoder_loop
    assert "ec.profile = liveProfile;" in encoder_loop
    assert "ec.profile = m_config.profile" not in encoder_loop
    assert "encoder->SetProfile(liveProfile)" in encoder_loop
    set_prof_pos = encoder_loop.index("encoder->SetProfile(liveProfile)")
    assert "m_pendingProfile.store(int(liveProfile)" in encoder_loop[set_prof_pos:]
    sender_loop = block(vr, "void VrStream::RunSender(")
    assert "m_pendingProfile.exchange(-1" in sender_loop
    assert "m_sender.SetProfile(rc::ProfileFromId(pendingProfile))" in sender_loop
    encoder_header = (REPO / "pc/streamer/src/encode/encoder.h").read_text(encoding="utf-8")
    assert "virtual bool SetProfile(rc::StreamProfile /*profile*/) { return false; }" in encoder_header
    nvenc = (REPO / "pc/streamer/src/encode/nvenc_encoder.cpp").read_text(encoding="utf-8")
    set_profile = block(nvenc, "bool SetProfile(rc::StreamProfile profile) override")
    assert "const auto q = rc::ProfileParams(profile);" in set_profile
    assert "const auto plan = RatePlan(profile, now);" in set_profile
    assert "ApplyBudget(candidateConfig, plan);" in set_profile
    assert "candidateConfig.rcParams.minQP.qpInterP = qp;" in set_profile
    assert "nvEncReconfigureEncoder" in set_profile
    assert set_profile.index("if (!ok)") < set_profile.index("m_config.profile = profile;")
    assert set_profile.index("m_config.profile = profile;") < set_profile.index("m_encodeConfig = candidateConfig;")
    assert 'GetEnvironmentVariableA("RINCAST_CADENCE_FILL", text, sizeof(text))' in nvenc
    assert "if (text[i] != '1') return false;" in nvenc
    rate_plan = block(nvenc, "rc::EncoderRatePlan RatePlan(rc::StreamProfile profile, int64_t now) const")
    assert "CadenceFillExperiment() && m_cappedVbr" in rate_plan
    assert "profile == rc::StreamProfile::Quality" in rate_plan
    assert "!m_config.desktop &&\n                                 !startup && m_config.fps > 0" in rate_plan
    assert "const bool pressure = !cadenceFill &&" in rate_plan
    assert "fillOn && !cadenceFill, cadenceFill, m_config.maxFrameKb);" in rate_plan
    reconfigure = block(nvenc, "void ReconfigureRate(int64_t now)")
    assert "ApplyBudget(candidateConfig, plan);" in reconfigure
    assert "rc::ClampVbvInitialDelay(candidateConfig.rcParams.vbvInitialDelay, plan.budget.vbvBufferSize)" in reconfigure
    assert "candidateInit.frameRateNum = plan.rateNum;" in reconfigure
    assert "const bool ok = rc::ApplyEncoderRateTransaction(" in reconfigure
    assert reconfigure.index("const bool ok = rc::ApplyEncoderRateTransaction(") < reconfigure.index("m_encodeConfig = candidateConfig;")
    assert "// resetEncoder/forceIDR 为零" in reconfigure
    assert "RINCAST_CADENCE_FILL" not in settings
    assert "RINCAST_CADENCE_FILL" not in config_header
    motion_header = (REPO / "pc/streamer/src/stream/motion_estimator.h").read_text(encoding="utf-8")
    motion_cpp = (REPO / "pc/streamer/src/stream/motion_estimator.cpp").read_text(encoding="utf-8")
    assert "static constexpr int kReadbackSlots = 4;" in motion_header
    assert "Microsoft::WRL::ComPtr<ID3D11Texture2D> m_staging[kReadbackSlots];" in motion_header
    assert "Microsoft::WRL::ComPtr<ID3D11Query> m_readQuery[kReadbackSlots];" in motion_header
    assert "bool m_readPending[kReadbackSlots]{};" in motion_header
    assert "bool HasPendingRead() const" in motion_header
    assert "void ResetPrevious()" in motion_header
    assert "bool QueueRead(ID3D11DeviceContext* ctx, const rc::MotionReadbackTiming& timing);" in motion_header
    assert "bool TryRead(ID3D11DeviceContext* ctx, std::vector<float>& out, rc::MotionReadbackTiming& timing, bool& slotConsumed);" in motion_header
    queue_read = block(motion_cpp, "bool MotionEstimator::QueueRead(")
    assert "ctx->CopyResource(m_staging[slot].Get(), m_field.tex.Get());" in queue_read
    assert "ctx->End(m_readQuery[slot].Get());" in queue_read
    assert "m_readPending[slot] = true;" in queue_read
    try_read = block(motion_cpp, "bool MotionEstimator::TryRead(")
    assert "D3D11_ASYNC_GETDATA_DONOTFLUSH" in try_read
    assert "if (!done) return false;" in try_read or "if (query != S_OK || !done) return false;" in try_read
    done_guard = "if (!done) return false;" if "if (!done) return false;" in try_read else "if (query != S_OK || !done) return false;"
    assert try_read.index(done_guard) < try_read.index("D3D11_MAP_READ, 0, &map")
    assert try_read.index("D3D11_MAP_READ, 0, &map") < try_read.rindex("m_readPending[slot] = false;")
    sync_read = block(motion_cpp, "bool MotionEstimator::Read(")
    assert "D3D11_MAP_READ, 0, &map" in sync_read
    assert "D3D11_MAP_FLAG_DO_NOT_WAIT" not in sync_read
    assert 'GetEnvironmentVariableA("RINCAST_ASYNC_MOTION", text, sizeof(text)) == 1' in vr
    assert "text[0] == '0'" in vr
    run = block(vr, "void VrStream::Run(")
    motion_policy = (REPO / "shared/include/rc/motion_field.h").read_text(encoding="utf-8")
    assert "const bool asyncMotion = AsyncMotionReadback();" in run
    assert "rc::ShouldResetMotionPrevious(fs.frameIndex, lastMotionFrameIndex, motionSkipPending)" in run
    assert "if (!previousFrameIndex) return false;" in motion_policy
    assert "currentFrameIndex - previousFrameIndex != 1 &&" in motion_policy
    assert "!(deliberateSkipPending && currentFrameIndex - previousFrameIndex == 2)" in motion_policy
    assert "motion.ResetPrevious();" in run
    assert "if (motionValid && asyncMotion)" in run
    assert "motion.QueueRead(ctx.Get(), timing)" in run
    assert "WaitForMotionField(" in vr
    flow = block(vr, "void VrStream::LogFrameFlow(")
    assert flow.index("overruns1s %u") < flow.index("motionPending %u")
    assert "m_diagMotionPending = 0;" in flow
    assert "RINCAST_ASYNC_MOTION" not in settings
    assert "RINCAST_ASYNC_MOTION" not in config_header
    assert 'Enqueue(json{{"type", "_profile"}});' in block(CPP, "void ClientSession::OnStreamProfileChanged()")
    handler = block(block(CPP, "void ClientSession::HandleMessage("), "if (type == rc::msg::kUpdateSettings)")
    stats_handler = block(block(CPP, "void ClientSession::HandleMessage("), "if (type == rc::msg::kStats)")
    dispatch = '''void ClientSession::HandleMessage(const json& m) {
        ++handled;
        const std::string type=m.value("type","");
        if(type=="_profile") return ScheduleVideoRestart(true,true);
        if(type=="_rebuild") return RestartVideoForProfile(m.value("vr",false),m.value("desktop",false));
        if(type=="_vrRebuild") return ScheduleVideoRestart(true,false);
        if(type=="_pushUi") { App::Get().PushUi(App::Get().StateJson()); return; }
    ''' + handler + "\n" + stats_handler + "\n}\n"
    session_keys = block(SETTINGS_HEADER, "inline constexpr const char* kSessionSyncedKeys[] =") + ";"
    production_settings = "constexpr int kSettingsSchema=rc::kCurrentSettingsSchema;\n"
    production_settings += block(SETTINGS_HEADER, "struct TrustedDevice {") + ";\n"
    production_settings += block(SETTINGS_HEADER, "struct Settings {") + ";\n"
    profile_start = SETTINGS_HEADER.index("constexpr float kQualityProfileFovea")
    profile_end = SETTINGS_HEADER.index("constexpr int EffectiveVrBitrate(")
    production_settings += SETTINGS_HEADER[profile_start:profile_end] + block(
        SETTINGS_HEADER, "constexpr int EffectiveVrBitrate(") + "\n"
    source = PRELUDE.replace("// __SESSION_SYNCED_KEYS__", session_keys)
    source = source.replace("// __PRODUCTION_SETTINGS__", "namespace rcs {\n" + production_settings + "\n}")
    source = source.replace("// __VIDEO_SENDER_STATS__", block(VIDEO_SENDER_HEADER, "struct VideoSenderStats {") + ";")
    source = source.replace("__SETTING_TEST_DIR__", str(args.out / "persisted-settings"))
    source += block(HEADER, "struct ClientCaps") + ";\n" + block(HEADER, "struct ClientStreamSettings") + ";\n" + CLASS
    source += "constexpr int kStartRungForLog=1;\n" + block(CPP, "int ForcedRung(") + "\n"
    source += block(CPP, "static double ProfileDipAtMs(") + "\n"
    source += block(config_header, "inline rc::AutoTuneInput BuildAutoTuneInput(") + "\n"
    source += block(config_header, "inline float ResolveVrRefreshRate(") + "\n"
    source += "uint64_t SyncedSettingsRevisionFromJson(const json&);\n"
    source += "void MigrateSyncedSettingOwners(Settings&);\n"
    source += "bool MigrateSyncedSettingRevisions(Settings&);\n"
    source += "void MarkPcOwnedSyncedSettings(Settings&, const json&);\n"
    source += block(SETTINGS_CPP, "json Settings::ToJson(") + "\n"
    source += block(SETTINGS_CPP, "void Settings::FromJson(") + "\n"
    source += block(SETTINGS_CPP, "uint64_t SyncedSettingsRevisionEpoch(") + "\n"
    source += block(SETTINGS_CPP, "uint64_t SyncedSettingsRevisionFromJson(") + "\n"
    source += block(SETTINGS_CPP, "uint64_t NextSyncedSettingsRevision(") + "\n"
    source += "json NormalizePcSettingsChanges(const json&);\n"
    source += block(SETTINGS_CPP, "json NormalizePcSettingsChanges(") + "\n"
    source += "bool ValidSyncedSettingValue(const char*, const json&);\n"
    source += block(SETTINGS_CPP, "bool ValidSyncedSettingValue(") + "\n"
    source += block(SETTINGS_CPP, "uint64_t ApplyPcSettingsEdit(") + "\n"
    source += block(SETTINGS_CPP, "void MigrateSyncedSettingOwners(") + "\n"
    source += block(SETTINGS_CPP, "bool MigrateSyncedSettingRevisions(") + "\n"
    source += block(SETTINGS_CPP, "void MarkPcOwnedSyncedSettings(") + "\n"
    source += "namespace rcs {\n"
    source += block(SETTINGS_CPP, "json PcSettingsForLog(") + "\n"
    source += block(SETTINGS_CPP, "SettingsStore& SettingsStore::Get(") + "\n"
    source += block(SETTINGS_CPP, "void SettingsStore::Load(") + "\n"
    source += block(SETTINGS_CPP, "Settings SettingsStore::Snapshot(") + "\n"
    source += block(SETTINGS_CPP, "bool SettingsStore::Update(").replace("mutate(m_settings);", "mutate(m_settings); ++updates;") + "\n"
    source += block(SETTINGS_CPP, "bool SettingsStore::SaveLocked(") + "\n}\n"
    source += block(CPP, "bool ReadPcRevision(") + "\n"
    source += block(CPP, "bool ReadSettingsUpdateRevision(") + "\n"
    source += block(CPP, "bool HasSettingsSnapshot(") + "\n"
    source += block(CPP, "bool ValidSettingsUpdateEnvelope(") + "\n"
    source += settings_update.replace("App::SettingsUpdateForPc", "HeadsetAckEnvelope::SettingsUpdateForPc") + "\n"
    source += "\n".join(block(CPP, name) for name in methods) + "\n" + dispatch
    source += block(baseline, "void ClientSession::RestartVideoForProfile()").replace("ClientSession::RestartVideoForProfile()", "ClientSession::BaselineRestartVideoForProfile()")
    set_settings_start = set_settings.index("{") + 1
    set_settings_end = set_settings.rfind("}")
    remove_trusted = block(app, 'else if (type == "removeTrusted")')
    remove_trusted_body = remove_trusted[remove_trusted.index("{") + 1:remove_trusted.rfind("}")]
    remove_trusted_body = remove_trusted_body.replace('const std::string id = m.value("deviceId", "");', "", 1)
    ui_fixture = r'''
std::atomic<bool> g_recordLogs{false};
int closeStreamerLogCalls=0;
void CloseStreamerLog() { ++closeStreamerLogCalls; }
#include "util_log_filter.h"
namespace logfilter = rcs::logfilter;
std::atomic<int> g_logLevel{logfilter::kDetailStandard};
// Bound to the REAL header (review P2-d): a drift in kDetailStandard/ClampDetail is now a
// compile error in this harness instead of a silent mirror divergence.
static_assert(logfilter::kDetailStandard == 1 && logfilter::ClampDetail(-1) == 0 &&
                  logfilter::ClampDetail(7) == 2,
              "util_log_filter tier constants drifted");
struct UiServer {
    std::shared_ptr<ClientSession> session;
    std::shared_ptr<ClientSession> ActiveSession() { return session; }
};
struct UiFixture {
    UiServer m_server;
    std::vector<json> replies;
    int sideEffects=0;
    json lastChanges;
    json SettingsForUi() { return SettingsStore::Get().Snapshot().ToJson(true); }
    std::string ApplySettingSideEffects(const json& changes) { ++sideEffects; lastChanges=changes; return {}; }
    void Handle(const json& m) {
        const std::string requestId=m.value("requestId","");
        auto reply=[this,requestId](json payload) {
            payload["type"]="reply";
            payload["requestId"]=requestId;
            replies.push_back(std::move(payload));
        };
        __SET_SETTINGS_BODY__
    }
    void RemoveTrusted(const std::string& id) {
        auto reply=[this](json payload) {
            payload["type"]="reply";
            replies.push_back(std::move(payload));
        };
        __REMOVE_TRUSTED_BODY__
    }
};
'''.replace("__SET_SETTINGS_BODY__", set_settings[set_settings_start:set_settings_end]).replace(
        "__REMOVE_TRUSTED_BODY__", remove_trusted_body)
    source += ui_fixture
    source += TESTS
    # R32 P2-5: python-level stub <-> header alignment runs *before* cl.exe so the next
    # production rename cannot hide behind cl's exit 2 (== orchestrator SKIP, see _hard_fail).
    if not _check_client_session_stub_sync(CLASS, "\n".join(block(CPP, name) for name in methods)):
        return 1
    cpp = args.out / "settings-harness.cpp"
    cpp.write_text(source, encoding="utf-8")
    cache_candidates = [REPO / "build/pc/CMakeCache.txt", REPO / "build/CMakeCache.txt"]
    cache_path = next((p for p in cache_candidates if p.exists()), None)
    assert cache_path is not None, "CMakeCache.txt not found under build/pc or build"
    cache = cache_path.read_text(encoding="utf-8")
    compiler_bin = Path(re.search(r"^CMAKE_AR:FILEPATH=(.*)$", cache, re.M)[1]).parent
    msvc = compiler_bin.parents[2]
    sdk = Path(os.environ.get("ProgramFiles(x86)", r"C:\Program Files (x86)")) / "Windows Kits/10"
    version = sorted(p.name for p in (sdk / "Include").iterdir() if (p / "um/Windows.h").exists())[-1]
    env = {k: os.environ[k] for k in ("SYSTEMROOT", "WINDIR", "TEMP", "TMP") if k in os.environ}
    env["PATH"] = str(compiler_bin) + r";C:\Windows\System32"
    env["INCLUDE"] = ";".join(map(str, [msvc / "include", sdk / "Include" / version / "ucrt", sdk / "Include" / version / "shared", sdk / "Include" / version / "um", REPO / "third_party", REPO / "shared/include", REPO / "pc/streamer/src"]))
    env["LIB"] = ";".join(map(str, [msvc / "lib/x64", sdk / "Lib" / version / "ucrt/x64", sdk / "Lib" / version / "um/x64"]))
    exe = args.out / "settings-harness.exe"
    repo_includes = [REPO / "shared/include", REPO / "pc/streamer/src"]
    settings_cmd = [str(compiler_bin / "cl.exe"), "/nologo", "/utf-8", "/std:c++20", "/EHsc", "/O2", "/DNDEBUG", str(cpp), "/Fe:" + str(exe)]
    rc = _compile_cached_harness(settings_cmd, [cpp], repo_includes, exe, args.out / "settings-harness-build.log", args.out, env)
    if rc:
        return _hard_fail(rc)
    result = subprocess.run([str(exe)], capture_output=True, timeout=20)
    (args.out / "settings-harness-result.json").write_bytes(result.stdout)
    print((result.stdout + result.stderr).decode("utf-8", errors="replace"))
    # Registry/runtime/session boundaries cannot be executed safely in this CPU harness;
    # guard their production call sites so failed persistence cannot unlock later effects.
    malformed_guard = 'if (m.contains("settings") && !m["settings"].is_object())'
    assert malformed_guard in set_settings, "setSettings lacks a pre-normalization object guard"
    assert set_settings.index(malformed_guard) < set_settings.index("NormalizePcSettingsChanges(")
    assert set_settings.index("throw std::invalid_argument") < set_settings.index("NormalizePcSettingsChanges(")
    session_started = block(app, "void App::OnSessionStarted(", "pc/streamer/src/app.cpp")
    session_writer = session_started.index("SettingsStore::Get().Update(")
    assert "if (remember && !SettingsStore::Get().Update(" in session_started
    assert 'RC_LOGW("Failed to remember trusted device; proceeding with live session UI state");' in session_started
    assert "return;" not in session_started[session_started.index("RC_LOGW(\"Failed to remember trusted device"):session_started.index("PushUi(")]
    rollback_writer = effects.index("SettingsStore::Get().Update(")
    assert "if (!SettingsStore::Get().Update(" in effects
    assert effects.index("return", rollback_writer) < effects.index("m_cloud.Wake()")
    assert effects.index("return", rollback_writer) < effects.index("m_oscEye.ConfigureSources(")
    assert effects.index("return", rollback_writer) < effects.index("session->OnSettingsChanged(")
    assert 'reply({{"ok", false}, {"error", "Failed to save settings"}})' in remove_trusted
    assert remove_trusted.index('reply({{"ok", false}') < remove_trusted.index('reply({{"ok", true}}')
    openxr_runtime = block(app, 'else if (type == "setOpenXrRuntime")', "pc/streamer/src/app.cpp")
    openxr_save = openxr_runtime.index("SettingsStore::Get().Update(")
    assert "if (!SettingsStore::Get().Update(" in openxr_runtime
    assert openxr_save < openxr_runtime.index("openxr::SetActiveRuntime("), "OpenXR runtime changed before persistence"
    assert "const bool restored = SettingsStore::Get().Update(" in openxr_runtime
    assert openxr_runtime.index("const bool restored = SettingsStore::Get().Update(") < openxr_runtime.rindex('reply({{"ok", false}')
    assert app.count("SettingsStore::Get().Update(") == 6, "new app.cpp settings writer bypassed persistence guards"
    auto_tune_persistence = block(CPP, "void ClientSession::RunAutoTune(", "pc/streamer/src/session/client_session.cpp")
    cbr_update = "saved = SettingsStore::Get().Update([](Settings& s) { s.qualityProfileCbr = false; });"
    assert cbr_update in auto_tune_persistence, "auto-CBR persistence failure still reaches stream rebuild"
    assert "if (!SettingsStore::Get().Update(" not in auto_tune_persistence, "settings-store I/O still runs with m_mutex held"
    assert auto_tune_persistence.index(cbr_update) < auto_tune_persistence.index("if (!saved) return;")
    assert auto_tune_persistence.index("if (!saved) return;") < auto_tune_persistence.index("if (needRebuild) EnqueueLocked(")
    cbr_start = auto_tune_persistence.index("case rc::AutoAction::CbrOff:")
    fovea_start = auto_tune_persistence.index("case rc::AutoAction::FoveaOn:")
    profile_start = auto_tune_persistence.index("case rc::AutoAction::ProfileDown:")
    cbr_case = auto_tune_persistence[cbr_start:fovea_start]
    fovea_case = auto_tune_persistence[fovea_start:profile_start]
    assert 'EnqueueLocked(json{{"type", "_pushUi"}});' in cbr_case
    assert cbr_case.index("lock.unlock();") < cbr_case.index("std::lock_guard syncLock(m_syncMutex);") < cbr_case.index(cbr_update)
    assert cbr_case.index(cbr_update) < cbr_case.index("lock.lock();") < cbr_case.index('EnqueueLocked(json{{"type", "_pushUi"}});')
    assert fovea_case.index("lock.unlock();") < fovea_case.index("std::lock_guard syncLock(m_syncMutex);") < fovea_case.index("EnableAutoFoveationLocked();")
    assert fovea_case.index("EnableAutoFoveationLocked();") < fovea_case.index("lock.lock();")
    assert fovea_case.index("lock.lock();") < fovea_case.index("if (!saved) return;") < fovea_case.index('EnqueueLocked(json{{"type", "_serverInfo"}});')
    assert 'EnqueueLocked(json{{"type", "_pushUi"}});' in fovea_case
    stats_tick = block(CPP, "if (type == rc::msg::kStats) {", "pc/streamer/src/session/client_session.cpp")
    assert stats_tick.index("const Settings pcAuto = SettingsStore::Get().Snapshot();") < stats_tick.index("std::unique_lock lock(m_mutex);")
    assert "RunAutoTune(lock, pcAuto);" in stats_tick
    assert "SettingsStore::Get()" not in stats_tick[stats_tick.index("std::unique_lock lock(m_mutex);"):]
    enable_fovea = block(CPP, "bool ClientSession::EnableAutoFoveationLocked(")
    assert enable_fovea.index("SettingsStore::Get().Update(") < enable_fovea.index("return false;") < enable_fovea.index("std::lock_guard lock(m_mutex);")
    assert "throw" not in enable_fovea
    own_fn = block(CPP, "void ClientSession::OwnSyncedSettings(")
    assert own_fn.index("std::lock_guard syncLock(m_syncMutex);") < own_fn.index("SettingsStore::Get().Update(") < own_fn.index("std::lock_guard lock(m_mutex);")
    adopt_fn = block(CPP, "bool ClientSession::AdoptHeadsetOwnedSettings()")
    assert adopt_fn.index("std::lock_guard syncLock(m_syncMutex);") < adopt_fn.index("return AdoptHeadsetOwnedSettingsLocked(settings, owned);")
    ui_fn = block(CPP, "json ClientSession::SyncedSettingsForUi(")
    assert ui_fn.index("std::lock_guard syncLock(m_syncMutex);") < ui_fn.index("SettingsStore::Get().Snapshot();") < ui_fn.index("std::lock_guard lock(m_mutex);")
    harness_failed = result.returncode
    headset_file = "headset/app/src/main/cpp/app/app.cpp"
    r3_body = block(HEADSET_CPP, "static json HeadsetSettingsForLog(const HeadsetSettings& s) {", headset_file) + "\n"
    r3_body += block(HEADSET_CPP, "bool App::SaveSettings() {", headset_file) + "\n"
    r3_body += block(HEADSET_CPP, "static json SyncedSettingsSnapshot(const HeadsetSettings& s) {", headset_file) + "\n"
    r3_body += block(HEADSET_CPP, "bool App::PrepareSettingsSyncForPc(", headset_file) + "\n"
    r3_body += block(HEADSET_CPP, "bool App::ApplyServerInfo(", headset_file) + "\n"
    r3_body += block(HEADSET_CPP, "void App::ConnectLan(", headset_file) + "\n"
    r3_body += block(HEADSET_CPP, "void App::ConnectCloud(", headset_file) + "\n"
    r3_body += block(HEADSET_CPP, "void App::RestoreSettingsSyncState(", headset_file) + "\n"
    r3_body += block(HEADSET_CPP, "void App::MarkLocalSyncedSettings(", headset_file) + "\n"
    r3_body += block(HEADSET_CPP, "bool App::ApplyPcSettings(", headset_file) + "\n"
    r3_body += block(HEADSET_CPP, "void App::ApplyStreamSettings(", headset_file) + "\n"
    r3_body += block(HEADSET_CPP, "void App::ApplyAudioRuntimeFromSettings(", headset_file) + "\n"
    r3_body += settings_update + "\n"
    if not _check_r3_stub_sync(R3_PRELUDE, r3_body):
        return 1
    r3_source = R3_PRELUDE + r3_body + R3_TESTS
    r3_cpp = args.out / "headset-audio-harness.cpp"
    r3_cpp.write_text(r3_source, encoding="utf-8")
    r3_exe = args.out / "headset-audio-harness.exe"
    r3_cmd = [str(compiler_bin / "cl.exe"), "/nologo", "/utf-8", "/std:c++20", "/EHsc", "/O2", "/DNDEBUG", str(r3_cpp), "/Fe:" + str(r3_exe)]
    r3_rc = _compile_cached_harness(r3_cmd, [r3_cpp], repo_includes, r3_exe, args.out / "headset-audio-harness-build.log", args.out, env)
    if r3_rc:
        return _hard_fail(r3_rc)
    r3_result = subprocess.run([str(r3_exe)], capture_output=True, timeout=20)
    (args.out / "headset-audio-harness-result.json").write_bytes(r3_result.stdout)
    print((r3_result.stdout + r3_result.stderr).decode("utf-8", errors="replace"))
    persistence_root = args.out / "headset-settings-io"
    persistence_cpp = args.out / "headset-settings-persistence.cpp"
    persistence_cpp.write_text(HEADSET_PERSISTENCE_TESTS, encoding="utf-8")
    persistence_exe = args.out / "headset-settings-persistence.exe"
    persistence_env = dict(env)
    persistence_env["INCLUDE"] += ";" + str(REPO / "headset/app/src/main/cpp")
    headset_settings_cpp = REPO / "headset/app/src/main/cpp/app/settings.cpp"
    persistence_cmd = [
        str(compiler_bin / "cl.exe"), "/nologo", "/utf-8", "/std:c++20", "/EHsc", "/O2", "/DNDEBUG",
        str(persistence_cpp), str(headset_settings_cpp), "/Fe:" + str(persistence_exe),
    ]
    persistence_includes = repo_includes + [REPO / "headset/app/src/main/cpp"]
    persistence_rc = _compile_cached_harness(
        persistence_cmd, [persistence_cpp, headset_settings_cpp], persistence_includes,
        persistence_exe, args.out / "headset-settings-persistence-build.log", args.out, persistence_env,
    )
    if persistence_rc:
        return _hard_fail(persistence_rc)
    persistence_result = subprocess.run([str(persistence_exe), str(persistence_root)], capture_output=True, timeout=20)
    (args.out / "headset-settings-persistence-result.json").write_bytes(persistence_result.stdout)
    print((persistence_result.stdout + persistence_result.stderr).decode("utf-8", errors="replace"))
    vr_body = block(HEADSET_CPP, "static int JsonInt(", headset_file) + "\n"
    vr_body += block(HEADSET_CPP, "static float JsonFloat(", headset_file) + "\n"
    vr_body += block(HEADSET_CPP, "static bool JsonOptionalInt(", headset_file) + "\n"
    vr_body += block(HEADSET_CPP, "static bool JsonOptionalNumber(", headset_file) + "\n"
    vr_body += block(HEADSET_CPP, "void App::ConfigureVrStream(", headset_file) + "\n"
    vr_source = VR_STREAM_PRELUDE + vr_body + VR_STREAM_TESTS
    vr_cpp = args.out / "vr-stream-config-harness.cpp"
    vr_cpp.write_text(vr_source, encoding="utf-8")
    vr_exe = args.out / "vr-stream-config-harness.exe"
    vr_cmd = [str(compiler_bin / "cl.exe"), "/nologo", "/utf-8", "/std:c++20", "/EHsc", "/O2", "/DNDEBUG", str(vr_cpp), "/Fe:" + str(vr_exe)]
    vr_rc = _compile_cached_harness(vr_cmd, [vr_cpp], repo_includes, vr_exe, args.out / "vr-stream-config-harness-build.log", args.out, env)
    if vr_rc:
        return _hard_fail(vr_rc)
    vr_result = subprocess.run([str(vr_exe)], capture_output=True, timeout=20)
    (args.out / "vr-stream-config-harness-result.json").write_bytes(vr_result.stdout)
    print((vr_result.stdout + vr_result.stderr).decode("utf-8", errors="replace"))
    failed = harness_failed or r3_result.returncode or persistence_result.returncode or vr_result.returncode
    return _hard_fail(failed)


if __name__ == "__main__":
    raise SystemExit(main())
