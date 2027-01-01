"""Standalone static contracts for the R33 P3 headset XR/net/audio cleanup (UX chain, isolated P3).

Registration: this script IS registered in tools/run-offline-gates.py PY_GATES
(line "test-headset-xr-p3-contracts"), so the gate runner executes it with the other
python contracts; it can also be run directly:

    python -I tools/test-headset-xr-p3-contracts.py

Every assertion below carries an in-memory negative mutation that runs on each pass:
each check must go RED when its mutation is applied (a mutation that cannot be detected
fails this script, keeping the gate itself honest - the r33 P2: assertions that stayed
green against a gutted implementation).

Scope (files owned by this P3 only):
  headset/app/src/main/cpp/xr/xr_context.h
  headset/app/src/main/cpp/xr/xr_context.cpp
  headset/app/src/main/cpp/xr/pico_legacy_backend.cpp
  headset/app/src/main/cpp/xr/pico_legacy_backend.h
  headset/app/src/main/cpp/xr/xr_input.cpp
  headset/app/src/main/cpp/net/stream_client.cpp
  headset/app/src/main/cpp/media/audio.h
  headset/app/src/main/cpp/media/audio.cpp
  headset/app/src/main/cpp/ui/window_detent_logic.h
  tools/headset-tests/main.cpp

Checks guard the P3 fixes from PLAN_20261228_R32_EXECUTION.md §1.3 / HANDOFF §5.1:
  1. AppSpace() reads m_appSpace under m_spaceMutex.
  2. RemovePlatformLogo() sets m_logoRemoved only inside the else-branch of the post-call
     ExceptionCheck (never on a latched early return, never unconditionally). Unrecoverable
     failures (class/method absent) latch m_logoGiveUp once and stop retrying; transient
     failures back off 1 s and give up after the cap; m_submittedFrames saturates below INT_MAX.
  3. READY wake-up restores the previous performance level instead of forcing low.
  4. Legacy XrInput::Init rebinds only after Shutdown() cleanup of OpenXR state.
  5. USB discovery branch has the same 64-entry bound as the network branch, the same 12 s expiry
     prune, holds m_mutex, drains at most kUsbDiscoveryBurst announces per wake, and evicts the
     oldest non-USB entry when full instead of starving LAN or blocking SetUsbNetwork/Stop.
  6. DetentCrossed: inline hysteresis constant, float-exactly-representable cast guard, and an
     overflow-free adjacency test (no 32-bit long subtraction); headset-tests cover the
     0.505/0.495 band edges, the negative side, multi-line jumps and extremes.
  7. AudioPlayer/MicCapture Linux thread constructions are wrapped in try/catch whose
     catch block is extracted verbatim and checked for every rollback step; MicCapture::Run
     is (void*)-stream by signature (the r33 P1: a no-arg Run broke the Linux build); the
     Android OpenAndStartStream closes the AAudio stream when stopRequested wins the race.
"""
from pathlib import Path
import re
import sys

REPO = Path(__file__).resolve().parent.parent

FILES = {
    "xr_context_h": "headset/app/src/main/cpp/xr/xr_context.h",
    "xr_context_cpp": "headset/app/src/main/cpp/xr/xr_context.cpp",
    "pico_legacy": "headset/app/src/main/cpp/xr/pico_legacy_backend.cpp",
    "pico_legacy_h": "headset/app/src/main/cpp/xr/pico_legacy_backend.h",
    "xr_input": "headset/app/src/main/cpp/xr/xr_input.cpp",
    "stream_client": "headset/app/src/main/cpp/net/stream_client.cpp",
    "audio_h": "headset/app/src/main/cpp/media/audio.h",
    "audio": "headset/app/src/main/cpp/media/audio.cpp",
    "detent": "headset/app/src/main/cpp/ui/window_detent_logic.h",
    "headset_tests": "tools/headset-tests/main.cpp",
}


def compact(source: str) -> str:
    stripped = re.sub(r"//[^\n]*|/\*[\s\S]*?\*/", "", source)
    return re.sub(r"\s+", "", stripped)


def extract_function(source: str, signature: str) -> str:
    bodies = extract_functions(source, signature)
    return bodies[0] if bodies else ""


def extract_functions(source: str, signature: str) -> list:
    """All brace-balanced function bodies for a signature (duplicated across platforms)."""
    out = []
    start = 0
    while True:
        idx = source.find(signature, start)
        if idx < 0:
            return out
        open_brace = source.find("{", idx)
        if open_brace < 0:
            return out
        depth = 0
        end = -1
        for i in range(open_brace, len(source)):
            ch = source[i]
            if ch == "{":
                depth += 1
            elif ch == "}":
                depth -= 1
                if depth == 0:
                    end = i
                    break
        if end < 0:
            return out
        out.append(source[idx:end + 1])
        start = end + 1


def bodies_with(bodies: list, needle: str) -> str:
    for body in bodies:
        if needle in compact(body):
            return body
    return ""


def catch_block(body: str) -> str:
    """The raw `} catch (...) { ... }` block that guards the m_thread = std::thread(...) ctor."""
    t = body.find("m_thread = std::thread(")
    if t < 0:
        return ""
    c = body.find("} catch (...) {", t)
    if c < 0:
        return ""
    depth = 0
    for i in range(c + 2, len(body)):
        if body[i] == "{":
            depth += 1
        elif body[i] == "}":
            depth -= 1
            if depth == 0:
                return body[c:i + 1]
    return ""


def load_sources() -> dict:
    return {key: (REPO / rel).read_text(encoding="utf-8") for key, rel in FILES.items()}


# ---- mutation helpers (all in-memory; nothing on disk is touched) ----

def mutate(srcs: dict, key: str, old: str, new: str):
    """Whole-file replace, once. Returns a modified copy, or None if the anchor is missing."""
    if old not in srcs[key]:
        return None
    out = dict(srcs)
    out[key] = srcs[key].replace(old, new, 1)
    return out


def mutate_after(srcs: dict, key: str, anchor: str, old: str, new: str):
    """First replace of `old` located after `anchor` (disambiguates duplicated declarations)."""
    src = srcs[key]
    a = src.find(anchor)
    m = src.find(old, a + len(anchor)) if a >= 0 else -1
    if a < 0 or m < 0:
        return None
    out = dict(srcs)
    out[key] = src[:m] + new + src[m + len(old):]
    return out


def mutate_in_body(srcs: dict, key: str, signature: str, old: str, new: str, needle: str = ""):
    """Replace inside one brace-balanced function body (the one containing `needle`, or the first)."""
    src = srcs[key]
    bodies = extract_functions(src, signature)
    body = bodies_with(bodies, needle) if needle else (bodies[0] if bodies else "")
    if not body or old not in body:
        return None
    out = dict(srcs)
    out[key] = src.replace(body, body.replace(old, new, 1), 1)
    return out


def mutate_in_catch(srcs: dict, key: str, signature: str, stmt: str, needle: str = "std::thread"):
    """Delete one statement from the thread-guarding catch block of the named function."""
    src = srcs[key]
    body = bodies_with(extract_functions(src, signature), needle)
    block = catch_block(body)
    if not block:
        return None
    stripped = re.sub(r"\n[ \t]*" + re.escape(stmt), "", block, count=1)
    if stripped == block:
        return None
    out = dict(srcs)
    out[key] = src.replace(body, body.replace(block, stripped, 1), 1)
    return out


# ---- source accessors shared by checks ----

def start_locked_body(srcs: dict) -> str:
    return bodies_with(extract_functions(srcs["audio"], "bool AudioPlayer::StartLocked("), "std::thread")


def restart_worker_body(srcs: dict) -> str:
    return bodies_with(extract_functions(srcs["audio"], "void AudioPlayer::RestartWorker("), "std::thread")


def mic_start_body(srcs: dict) -> str:
    # Both platform StartImpl bodies spawn threads (Android runs a WorkerLoop thread); the
    # PulseAudio one is pinned by the by-value Run(stream) lambda it wraps in try/catch.
    return bodies_with(extract_functions(srcs["audio"], "bool MicCapture::StartImpl("),
                       "m_thread=std::thread([this,stream]{Run(stream);})")


def oss_body(srcs: dict) -> str:
    return bodies_with(extract_functions(srcs["audio"], "AAudioStream* AudioPlayer::OpenAndStartStream("),
                       "AAudioStream_requestStart")


def logo_body(srcs: dict) -> str:
    return extract_function(srcs["pico_legacy"], "void PicoLegacyBackend::RemovePlatformLogo(")


def logo_header(srcs: dict) -> str:
    return srcs["pico_legacy_h"]


def _usb_loop(srcs: dict):
    """(compacted `while(...)` header, compacted loop body) for the USB discovery loop."""
    disc = compact(extract_function(srcs["stream_client"], "void Discovery::Run()"))
    usb_open = disc.find("while(m_usbSocket.IsOpen()")
    if usb_open < 0:
        return "", ""
    brace = disc.find("{", usb_open)
    depth = 0
    for i in range(brace, len(disc)):
        if disc[i] == "{":
            depth += 1
        elif disc[i] == "}":
            depth -= 1
            if depth == 0:
                return disc[usb_open:i + 1], disc[brace:i + 1]
    return "", ""


def usb_loop(srcs: dict) -> str:
    return _usb_loop(srcs)[0]


def usb_branch(srcs: dict) -> str:
    return _usb_loop(srcs)[1]


def crossed_body(srcs: dict) -> str:
    return extract_function(srcs["detent"], "bool DetentCrossed(")


def thread_try_catch_ok(body: str) -> bool:
    sl = compact(body)
    thread_pos = sl.find("m_thread=std::thread(")
    if thread_pos < 0:
        return False
    try_pos = sl.rfind("try{", 0, thread_pos)
    catch_pos = sl.find("}catch(...){", thread_pos)
    return 0 <= try_pos < thread_pos < catch_pos


def catch_has(body: str, *fragments: str) -> bool:
    cb = compact(catch_block(body))
    return bool(cb) and all(f in cb for f in fragments)


# ---- the checks: (name, predicate, mutator) ----

CHECKS = [
    (
        "AppSpace() reads m_appSpace under m_spaceMutex",
        lambda s: "XrSpaceAppSpace()constoverride{std::lock_guard<std::mutex>lock(m_spaceMutex);returnm_appSpace;}"
        in compact(s["xr_context_h"]),
        lambda s: mutate_in_body(s, "xr_context_h", "XrSpace AppSpace() const override {",
                                 "lock_guard<std::mutex> lock(m_spaceMutex);", "lock_guard<std::mutex> lock(m_frameLock);"),
    ),
    (
        "m_spaceMutex is mutable (const accessor can lock it)",
        lambda s: "mutablestd::mutexm_spaceMutex;" in compact(s["xr_context_h"]),
        lambda s: mutate(s, "xr_context_h", "mutable std::mutex m_spaceMutex;", "std::mutex m_spaceMutex;"),
    ),
    (
        "RemovePlatformLogo() definition exists",
        lambda s: bool(logo_body(s)),
        lambda s: mutate(s, "pico_legacy", "void PicoLegacyBackend::RemovePlatformLogo() {",
                         "void PicoLegacyBackend::RemovePlatformLogoRenamed() {"),
    ),
    (
        "RemovePlatformLogo sets m_logoRemoved exactly once",
        lambda s: len(re.findall(r"m_logoRemoved\s*=\s*true\s*;", logo_body(s))) == 1,
        lambda s: mutate_in_body(s, "pico_legacy", "void PicoLegacyBackend::RemovePlatformLogo(",
                                 "m_logoRemoved = true;", "m_logoRemoved = true;\n            m_logoRemoved = true;"),
    ),
    (
        "m_logoRemoved=true lives in the else-branch after CallStaticVoidMethod + ExceptionCheck",
        lambda s: bool(re.search(
            r"CallStaticVoidMethod\(localCls,id\);if\(env->ExceptionCheck\(\)\)\{.*?\}else\{m_logoRemoved=true;",
            compact(logo_body(s)))),
        lambda s: mutate_in_body(s, "pico_legacy", "void PicoLegacyBackend::RemovePlatformLogo(",
                                 "env->CallStaticVoidMethod(localCls, id);",
                                 "env->CallStaticVoidMethod(localCls, id);\n        m_logoRemoved = true;"),
    ),
    (
        "missing prerequisites must not latch m_logoRemoved (retry later)",
        lambda s: "m_logoRemoved=true;return;" not in compact(logo_body(s)),
        lambda s: mutate_in_body(s, "pico_legacy", "void PicoLegacyBackend::RemovePlatformLogo(",
                                 "return;  // prerequisites not up yet: retry on a later frame",
                                 "m_logoRemoved = true;\n            return;"),
    ),
    (
        "RemovePlatformLogo: missing class latches an unrecoverable give-up (no per-frame retry)",
        lambda s: "if(!m_vrActivityClass){m_logoGiveUp=true;" in compact(logo_body(s)),
        lambda s: mutate_in_body(s, "pico_legacy", "void PicoLegacyBackend::RemovePlatformLogo(",
                                 "m_logoGiveUp = true;\n            RC_LOGW(\"Neo 2: VrActivity class unavailable; giving up on platform logo\");",
                                 "RC_LOGW(\"Neo 2: VrActivity class unavailable; giving up on platform logo\");"),
    ),
    (
        "RemovePlatformLogo: missing static method latches an unrecoverable give-up",
        lambda s: "if(!id){m_logoGiveUp=true;" in compact(logo_body(s)),
        lambda s: mutate_in_body(s, "pico_legacy", "void PicoLegacyBackend::RemovePlatformLogo(",
                                 "m_logoGiveUp = true;\n        RC_LOGW(\"Neo 2: VrActivity.removePlatformLogo not found; giving up on platform logo\");",
                                 "RC_LOGW(\"Neo 2: VrActivity.removePlatformLogo not found; giving up on platform logo\");"),
    ),
    (
        "RemovePlatformLogo: transient failures back off 1 s and give up after the cap",
        lambda s: ("m_logoRetryAfterNs=nowNs+kLogoRetryBackoffNs;" in compact(logo_body(s))
                   and "++m_logoRetries>=kLogoMaxTransientRetries" in compact(logo_body(s))),
        lambda s: dict(s, pico_legacy=s["pico_legacy"]
                       .replace("m_logoRetryAfterNs = nowNs + kLogoRetryBackoffNs;", "m_logoRetryAfterNs = 0;")
                       .replace("++m_logoRetries >= kLogoMaxTransientRetries", "false")),
    ),
    (
        "RemovePlatformLogo: header holds give-up/backoff state and submitted-frame cap",
        lambda s: all(n in compact(logo_header(s)) for n in [
            "m_logoGiveUp=false;", "m_logoRetries=0;", "m_logoRetryAfterNs=0;",
            "kLogoSubmittedFrameCap=1'000'000", "kLogoMaxTransientRetries=5",
            "kLogoRetryBackoffNs=1'000'000'000LL"]),
        lambda s: mutate(s, "pico_legacy_h", "bool m_logoGiveUp = false;", "bool m_logoGiveUp = true;"),
    ),
    (
        "m_submittedFrames saturates at the cap (no signed-overflow increment)",
        lambda s: "if(m_submittedFrames<kLogoSubmittedFrameCap)++m_submittedFrames;" in compact(s["pico_legacy"]),
        lambda s: mutate(s, "pico_legacy",
                         "if (m_submittedFrames < kLogoSubmittedFrameCap) ++m_submittedFrames;",
                         "++m_submittedFrames;"),
    ),
    (
        "READY wake-up restores m_perfHigh",
        lambda s: "SetPerformanceLevels(m_perfHigh);" in compact(s["xr_context_cpp"]),
        lambda s: mutate(s, "xr_context_cpp", "SetPerformanceLevels(m_perfHigh);", "SetPerformanceLevels();"),
    ),
    (
        "no bare SetPerformanceLevels() default-low call on wake-up",
        lambda s: "SetPerformanceLevels();" not in compact(s["xr_context_cpp"]),
        lambda s: mutate(s, "xr_context_cpp", "SetPerformanceLevels(m_perfHigh);", "SetPerformanceLevels();"),
    ),
    (
        "legacy XrInput::Init calls Shutdown() before binding m_legacy",
        lambda s: (lambda b: (lambda bc: bc.find("Shutdown();") >= 0
                              and bc.find("m_legacy=&xr;") > bc.find("Shutdown();"))(compact(b)))(
            extract_function(s["xr_input"], "bool XrInput::Init(PicoLegacyBackend&")),
        lambda s: mutate_in_body(s, "xr_input", "bool XrInput::Init(PicoLegacyBackend&", "Shutdown();", ";"),
    ),
    (
        "USB discovery loop exists",
        lambda s: bool(usb_branch(s)),
        lambda s: mutate_in_body(s, "stream_client", "void Discovery::Run()", "while (m_usbSocket.IsOpen()", "for (;"),
    ),
    (
        "USB discovery branch: exact 64-entry bound for unknown PCs",
        lambda s: "knownUsb==m_pcs.end()&&m_pcs.size()>=64" in usb_branch(s),
        lambda s: mutate_in_body(s, "stream_client", "void Discovery::Run()",
                                 "m_pcs.size() >= 64", "m_pcs.size() >= 128", "m_usbSocket.IsOpen()"),
    ),
    (
        "USB discovery branch: prunes entries older than 12 s under m_mutex",
        lambda s: ("now-it->second.lastSeenNs>12'000'000'000LL" in usb_branch(s)
                   and "std::lock_guardpcs(m_mutex);" in usb_branch(s)),
        lambda s: mutate_in_body(s, "stream_client", "void Discovery::Run()",
                                 "if (now - it->second.lastSeenNs > 12'000'000'000LL) it = m_pcs.erase(it);",
                                 "if (false) it = m_pcs.erase(it);", "m_usbSocket.IsOpen()"),
    ),
    (
        "USB discovery loop drains at most kUsbDiscoveryBurst announces per wake",
        lambda s: "while(m_usbSocket.IsOpen()&&burst<kUsbDiscoveryBurst" in usb_loop(s),
        lambda s: mutate_in_body(s, "stream_client", "void Discovery::Run()",
                                 "burst < kUsbDiscoveryBurst &&", "", "m_usbSocket.IsOpen()"),
    ),
    (
        "USB discovery branch: full map evicts the oldest non-USB entry before inserting",
        lambda s: ("it->second.viaUsb)continue" in usb_branch(s)
                   and "m_pcs.erase(evict)" in usb_branch(s)),
        lambda s: mutate_in_body(s, "stream_client", "void Discovery::Run()",
                                 "m_pcs.erase(evict);", "(void)evict;", "m_usbSocket.IsOpen()"),
    ),
    (
        "kDetentHysteresis is inline constexpr (one definition across TUs)",
        lambda s: "inlineconstexprfloatkDetentHysteresis=0.02f;" in compact(s["detent"]),
        lambda s: mutate(s, "detent", "inline constexpr float kDetentHysteresis = 0.02f;",
                         "constexpr float kDetentHysteresis = 0.02f;"),
    ),
    (
        "Detent cast guard uses a float-exactly-representable long magnitude",
        lambda s: ("2147483520.f" in compact(s["detent"])
                   and "2147483647.f" not in compact(s["detent"])),
        lambda s: dict(s, detent=s["detent"].replace("2147483520.f", "2147483647.f")),
    ),
    (
        "DetentCrossed uses overflow-free adjacency (no long subtraction)",
        lambda s: (lambda c: "next==index+1||index==next+1" in c
                              and "next-index" not in c and "index-next" not in c)(compact(crossed_body(s))),
        lambda s: mutate_in_body(s, "detent", "bool DetentCrossed(",
                                 "const bool adjacent = next == index + 1 || index == next + 1;",
                                 "const long diff = next > index ? next - index : index - next;\n        const bool adjacent = diff == 1;"),
    ),
    (
        "headset-tests cover 0.505/0.495 band edges, negative side, jumps and extremes",
        lambda s: all(n in compact(s["headset_tests"]) for n in [
            "DetentCrossed(0.505f,0.25f,e)", "DetentCrossed(0.495f,0.25f,e)",
            "DetentCrossed(-0.51f,0.25f,n)", "DetentCrossed(1e30f,1.f,x)",
            "DetentCrossed(-1e30f,1.f,x)"]),
        lambda s: mutate(s, "headset_tests",
                         "CHECK(rv::DetentCrossed(0.505f, 0.25f, e));", ""),
    ),
    (
        "AudioPlayer StartLocked: thread ctor inside try/catch",
        lambda s: thread_try_catch_ok(start_locked_body(s)),
        lambda s: mutate_in_body(s, "audio", "bool AudioPlayer::StartLocked(",
                                 "try {\n        m_thread = std::thread", "if (true) {\n        m_thread = std::thread",
                                 "std::thread"),
    ),
    (
        "AudioPlayer StartLocked catch: releases the opened stream",
        lambda s: catch_has(start_locked_body(s), "pa_simple_free(static_cast<pa_simple*>(m_stream));"),
        lambda s: mutate_in_catch(s, "audio", "bool AudioPlayer::StartLocked(",
                                  "pa_simple_free(static_cast<pa_simple*>(m_stream));"),
    ),
    (
        "AudioPlayer StartLocked catch: clears m_stream",
        lambda s: catch_has(start_locked_body(s), "m_stream=nullptr;"),
        lambda s: mutate_in_catch(s, "audio", "bool AudioPlayer::StartLocked(", "m_stream = nullptr;"),
    ),
    (
        "AudioPlayer StartLocked catch: clears m_running",
        lambda s: catch_has(start_locked_body(s), "m_running=false;"),
        lambda s: mutate_in_catch(s, "audio", "bool AudioPlayer::StartLocked(", "m_running = false;"),
    ),
    (
        "AudioPlayer StartLocked catch: returns false",
        lambda s: catch_has(start_locked_body(s), "returnfalse;"),
        lambda s: mutate_in_catch(s, "audio", "bool AudioPlayer::StartLocked(", "return false;"),
    ),
    (
        "AudioPlayer RestartWorker: thread ctor inside try/catch",
        lambda s: thread_try_catch_ok(restart_worker_body(s)),
        lambda s: mutate_in_body(s, "audio", "void AudioPlayer::RestartWorker(",
                                 "try {\n            m_thread = std::thread", "if (true) {\n            m_thread = std::thread",
                                 "std::thread"),
    ),
    (
        "AudioPlayer RestartWorker catch: releases the replacement stream",
        lambda s: catch_has(restart_worker_body(s), "pa_simple_free(static_cast<pa_simple*>(m_stream));"),
        lambda s: mutate_in_catch(s, "audio", "void AudioPlayer::RestartWorker(",
                                  "pa_simple_free(static_cast<pa_simple*>(m_stream));"),
    ),
    (
        "AudioPlayer RestartWorker catch: clears m_stream",
        lambda s: catch_has(restart_worker_body(s), "m_stream=nullptr;"),
        lambda s: mutate_in_catch(s, "audio", "void AudioPlayer::RestartWorker(", "m_stream = nullptr;"),
    ),
    (
        "AudioPlayer RestartWorker catch: clears m_running",
        lambda s: catch_has(restart_worker_body(s), "m_running=false;"),
        lambda s: mutate_in_catch(s, "audio", "void AudioPlayer::RestartWorker(", "m_running = false;"),
    ),
    (
        "AudioPlayer RestartWorker catch: reports a failed restart",
        lambda s: catch_has(restart_worker_body(s), "OnRestartResult(rc::NowNs(),false);"),
        lambda s: mutate_in_catch(s, "audio", "void AudioPlayer::RestartWorker(",
                                  "m_recovery.OnRestartResult(rc::NowNs(), false);"),
    ),
    (
        "AudioPlayer RestartWorker catch: returns",
        lambda s: catch_has(restart_worker_body(s), "return;"),
        lambda s: mutate_in_catch(s, "audio", "void AudioPlayer::RestartWorker(", "return;"),
    ),
    (
        "MicCapture StartImpl: thread ctor inside try/catch (T0.2)",
        lambda s: thread_try_catch_ok(mic_start_body(s)),
        lambda s: mutate_in_body(s, "audio", "bool MicCapture::StartImpl(",
                                 "try {\n        m_thread = std::thread([this, stream] { Run(stream); });",
                                 "m_thread = std::thread([this, stream] { Run(stream); });",
                                 "m_thread=std::thread([this,stream]{Run(stream);})"),
    ),
    (
        "MicCapture StartImpl catch: frees the capture handle (no double free in StopImpl)",
        lambda s: catch_has(mic_start_body(s), "pa_simple_free(static_cast<pa_simple*>(stream));"),
        lambda s: mutate_in_catch(s, "audio", "bool MicCapture::StartImpl(",
                                  "pa_simple_free(static_cast<pa_simple*>(stream));",
                                  "m_thread=std::thread([this,stream]{Run(stream);})"),
    ),
    (
        "MicCapture StartImpl catch: clears m_stream",
        lambda s: catch_has(mic_start_body(s), "m_stream=nullptr;"),
        lambda s: mutate_in_catch(s, "audio", "bool MicCapture::StartImpl(", "m_stream = nullptr;", "m_thread=std::thread([this,stream]{Run(stream);})"),
    ),
    (
        "MicCapture StartImpl catch: clears m_running and returns false",
        lambda s: catch_has(mic_start_body(s), "m_running=false;", "returnfalse;"),
        lambda s: mutate_in_catch(s, "audio", "bool MicCapture::StartImpl(", "return false;", "m_thread=std::thread([this,stream]{Run(stream);})"),
    ),
    (
        "MicCapture::Run declared as void Run(void* stream) in audio.h (T0.2 signature)",
        lambda s: bool(re.search(r"class\s+MicCapture[\s\S]*?void Run\(void\* stream\);", s["audio_h"])),
        lambda s: mutate_after(s, "audio_h", "class MicCapture", "void Run(void* stream);", "void Run();"),
    ),
    (
        "MicCapture::Run defined as (void* stream) and reads through the parameter (T0.2)",
        lambda s: (lambda b: "pa_simple_read(static_cast<pa_simple*>(stream)" in compact(b))(
            extract_function(s["audio"], "void MicCapture::Run(void* stream)")),
        lambda s: mutate(s, "audio", "void MicCapture::Run(void* stream) {", "void MicCapture::Run() {"),
    ),
    (
        "MicCapture StartImpl passes the stream to the thread by value (T0.2)",
        lambda s: "m_thread=std::thread([this,stream]{Run(stream);})" in compact(mic_start_body(s)),
        lambda s: mutate_in_body(s, "audio", "bool MicCapture::StartImpl(",
                                 "[this, stream] { Run(stream); }", "[this] { Run(); }", "m_thread=std::thread([this,stream]{Run(stream);})"),
    ),
    (
        "OpenAndStartStream: requestStart follows buffer-size setup",
        lambda s: (lambda c: (0 <= c.find("setBufferSizeInFrames") < c.find("AAudioStream_requestStart(stream)")))(
            compact(oss_body(s))),
        lambda s: mutate_in_body(s, "audio", "AAudioStream* AudioPlayer::OpenAndStartStream(",
                                 "AAudioStream_setBufferSizeInFrames(stream, framesPerBurst * 2);", "",
                                 "AAudioStream_requestStart"),
    ),
    (
        "OpenAndStartStream: stopRequested is rechecked after the buffer setup, before requestStart",
        lambda s: (lambda c: c.rfind("stopRequested->load(std::memory_order_acquire)",
                                     0, c.find("AAudioStream_requestStart(stream)")) >
                    c.find("setBufferSizeInFrames"))(compact(oss_body(s))),
        lambda s: mutate_in_body(s, "audio", "AAudioStream* AudioPlayer::OpenAndStartStream(",
                                 "if (stopRequested && stopRequested->load(std::memory_order_acquire)) {\n"
                                 "        AAudioStream_close(stream);\n"
                                 "        return nullptr;\n"
                                 "    }\n"
                                 "    const aaudio_result_t startRes",
                                 "const aaudio_result_t startRes", "AAudioStream_requestStart"),
    ),
    (
        "OpenAndStartStream: the winning stopRequested race closes the stream before returning",
        lambda s: (lambda c: c.rfind("if(stopRequested&&stopRequested->load(std::memory_order_acquire))"
                                     "{AAudioStream_close(stream);returnnullptr;}",
                                     0, c.find("AAudioStream_requestStart(stream)")) >
                    c.find("setBufferSizeInFrames"))(compact(oss_body(s))),
        lambda s: mutate_in_body(s, "audio", "AAudioStream* AudioPlayer::OpenAndStartStream(",
                                 "AAudioStream_close(stream);\n"
                                 "        return nullptr;\n"
                                 "    }\n"
                                 "    const aaudio_result_t startRes",
                                 "return nullptr;\n"
                                 "    }\n"
                                 "    const aaudio_result_t startRes", "AAudioStream_requestStart"),
    ),
]


def run_checks(srcs: dict) -> list:
    failures = []
    for name, fn, _ in CHECKS:
        try:
            ok = bool(fn(srcs))
        except Exception as e:  # a broken extractor is a broken gate, not a pass
            ok = False
            name = f"{name} (extractor error: {e})"
        if not ok:
            failures.append(name)
    return failures


def run_selftest(srcs: dict) -> list:
    """Every check's negative mutation must be REJECTED (the mutated check must go red)."""
    undetected = []
    for name, fn, mut in CHECKS:
        try:
            mutated = mut(dict(srcs))
        except Exception as e:
            undetected.append(f"{name} (mutation error: {e})")
            continue
        if mutated is None:
            undetected.append(f"{name} (mutation anchor not found - the check's own shape drifted)")
            continue
        try:
            still_green = bool(fn(mutated))
        except Exception:
            still_green = False
        if still_green:
            undetected.append(f"{name} (mutation survived - assertion is too weak)")
    return undetected


def main() -> int:
    srcs = load_sources()
    failures = run_checks(srcs)
    undetected = run_selftest(srcs)

    if failures:
        print("FAIL: headset XR P3 contracts rejected:")
        for f in failures:
            print("  - " + f)
    if undetected:
        print("FAIL: negative-mutation self-test (every mutation must turn its check red):")
        for u in undetected:
            print("  - " + u)
    if failures or undetected:
        return 1

    print(f"PASS: headset XR/net/audio P3 static contracts enforced ({len(CHECKS)} checks)")
    print(f"NEGATIVE-MUTATION SELF-TEST: {len(CHECKS)}/{len(CHECKS)} mutations REJECTED (100%)")
    print("Scope: source contract only; OpenXR, AAudio, PulseAudio and the Adreno runtime were not run")
    return 0


if __name__ == "__main__":
    sys.exit(main())
