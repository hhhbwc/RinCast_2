"""Contracts for the offline test suite itself.

Root causes this gate guards against (bugs that reached live builds despite green gates):
  1. Streamer modules never compiled by any offline test target (thread/session lifecycle bugs).
  2. Tests that encode the implementation's behaviour instead of the required invariant.
  3. Blocking teardown / retry decisions living only in monolithic .cpp flow (not unit-testable).
  4. Test functions defined but never registered in main(), silently not running.

R32 hardening (REVIEW_R32_GATE_TESTS_20261222 P1-3/P1-6, P2-1..P2-4):
  * Threading contracts no longer bind on local variable names (`s`, `[previous]`,
    `std::move(old)`): assertions are anchored to the function body, to ScheduleTeardown
    lambda *regions* (every Close/OnSessionEnded call must live inside a deferred region),
    and to member/method/protocol-string names only. Rename self-tests below prove the
    anchors survive variable renames; mutation self-tests prove they still reject.
  * extract_fn_compact masks string/char literal interiors (length-preserving) so braces
    written inside literals cannot truncate a function body; literal-based needles still run
    on the unmasked text (index alignment preserved).
  * The SDR white-level check replaced its whitespace-stripped literal
    `returntrue;}returnfalse;` with a structural rule over the final path loop.
  * Coverage scans every CMake file that may define streamer test targets, not just
    pc/CMakeLists.txt; an empty uncovered-ledger is now an INFO, not a FAIL (full coverage
    is the goal, and the old `bool(present)` made achieving it fail the gate).
  * Mutation labels are ledgered in EXPECTED_MUTATIONS: a stale needle or a silently
    dropped mutation is itself a gate failure.
"""
from pathlib import Path, PurePosixPath
import re
import sys

REPO = Path(__file__).resolve().parent.parent

MAIN_TESTS = REPO / "tools/streamer-tests/main.cpp"
# R32 P2-2: test targets that compile streamer TUs live in these files (verified by grep:
# add_executable appears in pc/CMakeLists.txt and pc/streamer/CMakeLists.txt; shared/core
# tests are listed for resilience if a streamer TU ever gets compiled there).
CMAKE_FILES = [
    REPO / "pc/CMakeLists.txt",
    REPO / "pc/streamer/CMakeLists.txt",
    REPO / "shared/CMakeLists.txt",
]
# pc-relative directory the ledger walks (unchanged).
STREAMER_SRC = REPO / "pc/streamer/src"
SERVER = REPO / "pc/streamer/src/net/stream_server.cpp"
SESSION = REPO / "pc/streamer/src/session/client_session.cpp"
DESKTOP = REPO / "pc/streamer/src/stream/desktop_stream.cpp"
CAPTURE = REPO / "pc/streamer/src/capture/desktop_capture.cpp"
REPROJ = REPO / "pc/driver-openvr/src/layer_reproj.h"

# Streamer TUs that no offline test target compiles today. Each entry is an explicit
# coverage decision (reason); remove an entry once the TU is linked by a *-test target.
UNCOVERED_ALLOWLIST = {
    "streamer/src/main.cpp": "process entry point",
    "streamer/src/app.cpp": "UI/IPC host, needs full app harness",
    "streamer/src/audio/audio.cpp": "WASAPI device path, only audio-check tool",
    "streamer/src/capture/remote_desktop_capture.cpp": "named-pipe CaptureHost client, hardware-bound",
    "streamer/src/cloud/cloud_client.cpp": "cloud HTTP, covered by static contracts",
    "streamer/src/games/game_library.cpp": "pure guards tested via header in streamer-tests",
    "streamer/src/input/ime_state.cpp": "header tests in streamer-tests; TU is Win32 glue",
    "streamer/src/input/input_injector.cpp": "SendInput/CaptureHost pipe, hardware-bound",
    "streamer/src/net/firewall.cpp": "Win32 firewall API glue",
    "streamer/src/net/stream_server.cpp": "session/server teardown guarded by this gate",
    "streamer/src/session/client_session.cpp": "session lifecycle guarded by this gate",
    "streamer/src/stream/desktop_stream.cpp": "GPU loop; retry schedule extracted + tested",
    "streamer/src/stream/vr_stream.cpp": "GPU capture/encode loop, hardware-bound",
    "streamer/src/vr/face_share.cpp": "VR bridge payload helpers, static contracts",
    "streamer/src/vr/playspace_hotkey.cpp": "header tests in streamer-tests; TU is Win32 hook glue",
    "streamer/src/vr/steamvr.cpp": "SteamVR process/file glue",
    # Official cross-platform base (Linux/posix and shared desktop stream ctor): no Windows
    # offline test target compiles these TUs; they are covered by the Linux build/static gates.
    "streamer/src/audio/steam_devices.cpp": "SteamVR audio device discovery, Linux/posix glue",
    "streamer/src/platform/linux/audio_linux.cpp": "official Linux audio backend",
    "streamer/src/platform/linux/desktop_stream_linux.cpp": "official Linux desktop capture loop",
    "streamer/src/platform/linux/encoder_linux.cpp": "official Linux encoder backend",
    "streamer/src/platform/linux/gpu_linux.cpp": "official Linux GPU backend",
    "streamer/src/platform/linux/input_linux.cpp": "official Linux input backend",
    "streamer/src/platform/linux/monitors_linux.cpp": "official Linux monitor enumeration",
    "streamer/src/platform/linux/util_linux.cpp": "official Linux util glue",
    "streamer/src/platform/posix/audio_devices_none.cpp": "official posix audio stub",
    "streamer/src/platform/posix/http_curl.cpp": "official posix HTTP backend",
    "streamer/src/platform/posix/main_terminal.cpp": "official posix process entry point",
    "streamer/src/platform/posix/system_posix.cpp": "official posix system glue",
    "streamer/src/platform/posix/util_posix.cpp": "official posix util glue",
    "streamer/src/platform/posix/vr_stream_unavailable.cpp": "official posix VR stream stub",
    "streamer/src/stream/desktop_stream_common.cpp": "OS-independent DesktopStream ctor/Start/Stop/Describe",
}


def compact(source: str) -> str:
    stripped = re.sub(r"//[^\n]*|/\*[\s\S]*?\*/", "", source)
    return re.sub(r"\s+", "", stripped)


def mask_literals(text: str) -> str:
    # R32 P2-1: replace the interior of every string/char literal with 'x' while keeping the
    # length identical, so brace balancing runs on the masked copy and every index still
    # transfers to the original. Three C++ lexer quirks must not mispair quotes:
    #   * digit separators (120'000'000'000LL) put an ODD number of apostrophes on one line —
    #     an apostrophe with digits on both sides is not a quote at all;
    #   * a char literal is short and same-line; an apostrophe that cannot close (stray text
    #     left by comment stripping) is skipped rather than opening a phantom mode;
    #   * raw strings R"delim( ... )delim" (layer_reproj.h, streamer-tests) carry unbalanced
    #     braces AND quotes in their bodies: the body is masked up to the real terminator.
    out = list(text)
    n = len(text)
    i = 0

    def mask_range(a: int, b: int):
        for k in range(a, b):
            if text[k] not in "\r\n":
                out[k] = "x"

    while i < n:
        ch = text[i]
        if ch == "'":
            if 0 < i < n - 1 and text[i - 1].isdigit() and text[i + 1].isdigit():
                i += 1
                continue  # digit separator
            j = i + 1
            closed = -1
            while j < n and j - i <= 12:
                if text[j] == "\\":
                    j += 2
                    continue
                if text[j] in "\r\n":
                    break
                if text[j] == "'":
                    closed = j
                    break
                j += 1
            if closed >= 0:
                mask_range(i + 1, closed)
                i = closed + 1
            else:
                i += 1
            continue
        if ch == '"':
            if i > 0 and text[i - 1] == "R":
                # raw string: delimiter = chars between this quote and the first '('
                d = i + 1
                while d < n and text[d] not in "(\";)]}":
                    d += 1
                if d < n and text[d] == "(":
                    delim = text[i + 1:d]
                    term = ")" + delim + '"'
                    end = text.find(term, d + 1)
                    if end >= 0:
                        mask_range(d + 1, end)
                        i = end + len(term)
                        continue
                i += 1
                continue
            j = i + 1
            while j < n:
                if text[j] == "\\":
                    if j + 1 < n:
                        out[j + 1] = "x"
                    j += 2
                    continue
                if text[j] == '"':
                    break
                if text[j] in "\r\n":
                    break  # unterminated (comment-stripping artifact): stop at line end
                out[j] = "x"
                j += 1
            i = j + 1
            continue
        i += 1
    return "".join(out)


def _match_brace(text: str, open_idx: int) -> int:
    depth = 0
    for i in range(open_idx, len(text)):
        if text[i] == "{":
            depth += 1
        elif text[i] == "}":
            depth -= 1
            if depth == 0:
                return i
    return -1


def extract_fn_compact2(source: str, signature: str):
    """Return (unmasked compacted function text, masked compacted text) or ("", "").

    Anchors are located on the masked copy (literal braces cannot cut the body short) but
    the returned text keeps its literals so string-based needles still work at identical
    indices. With several signature matches (R32: layer_reproj.h gained an overload) the
    *definition-shaped* ones (body brace right after the parameter list) are preferred and
    a WARN is printed instead of silently reading the wrong function.
    """
    src = compact(source)
    masked = mask_literals(src)
    sig = compact(signature)
    starts = [m.start() for m in re.finditer(re.escape(sig), masked)]
    if not starts:
        return "", ""
    if len(starts) > 1:
        print(f"NOTE: signature `{signature}` matches {len(starts)} sites; using the first definition-shaped one")
    chosen = None
    for s in starts:
        depth = 0
        i = s
        for i in range(s, len(masked)):
            ch = masked[i]
            if ch == "(":
                depth += 1
            elif ch == ")":
                depth -= 1
                if depth == 0:
                    break
        else:
            continue
        if i + 1 < len(masked) and masked[i + 1] == "{":
            chosen = (s, i + 1)
            break
    if chosen is None:
        return "", ""
    s, brace = chosen
    end = _match_brace(masked, brace)
    if end < 0:
        return "", ""
    return src[s:end + 1], masked[s:end + 1]


def _lambda_regions(fn_masked: str, opener: str = "ScheduleTeardown("):
    """Brace regions [(start, end)] of every lambda body passed directly to `opener`."""
    regions = []
    i = 0
    while True:
        j = fn_masked.find(opener, i)
        if j < 0:
            return regions
        b = fn_masked.find("{", j)
        if b < 0:
            return regions
        e = _match_brace(fn_masked, b)
        if e < 0:
            return regions
        regions.append((b, e))
        i = e + 1


def _all_inside(fn_text: str, regions, needle: str) -> bool:
    """Every occurrence of `needle` in fn_text must sit inside one of the masked regions."""
    i = 0
    while True:
        j = fn_text.find(needle, i)
        if j < 0:
            return True
        if not any(a < j < e for a, e in regions):
            return False
        i = j + 1


def check_test_registration(main_src: str) -> bool:
    defined = set(re.findall(r"void\s+(Test\w+)\s*\(\s*\)\s*\{", main_src))
    main_pos = main_src.find("int main()")
    if main_pos < 0:
        return False
    body = main_src[main_pos:]
    called = set(re.findall(r"\b(Test\w+)\s*\(\s*\)\s*;", body))
    missing = defined - called
    if missing:
        print("FAIL: test functions defined but not called in main():", sorted(missing))
    return bool(defined) and not missing


def _collect_test_targets(cmake_files):
    """(target, [pc-relative .cpp paths]) for every *-test/-tests executable."""
    out = []
    for f in cmake_files:
        if not f.is_file():
            continue
        text = f.read_text(encoding="utf-8", errors="replace")
        for m in re.finditer(r"add_executable\(\s*([^\s)]+)([\s\S]*?)\)", text):
            name = m.group(1)
            # R32 P2-2: strict test-target naming — `test`/`tests` as a whole word segment,
            # so future tools like "latest-tool" or "g-test" style names cannot masquerade.
            if not re.search(r"(^|[-_])tests?($|[-_])", name.lower()):
                continue
            srcs = []
            for s in re.findall(r"[A-Za-z0-9_./-]+\.cpp", m.group(2)):
                p = PurePosixPath(PurePosixPath(f.relative_to(REPO).as_posix()).parent, s.replace("\\", "/"))
                try:
                    rel = PurePosixPath(p).relative_to("pc")
                except ValueError:
                    continue  # shared/headset/tools source file: not part of this ledger
                srcs.append(rel.as_posix())
            out.append((name, srcs))
    return out


def check_compile_coverage(cmake_files, cpp_list: list, allow: dict) -> bool:
    covered = set()
    targets = _collect_test_targets(cmake_files)
    for _, srcs in targets:
        covered.update(srcs)
    present = [c for c in cpp_list if c not in covered]
    unlisted = [c for c in present if c not in allow]
    stale = [c for c in allow if c not in cpp_list or c in covered]
    if unlisted:
        print("FAIL: streamer TUs compiled by no offline test and not allow-listed:", unlisted)
    if stale:
        print("FAIL: stale UNCOVERED_ALLOWLIST entries (covered or removed):", sorted(stale))
    if not present:
        # R32 P2-3: full coverage used to FAIL (`bool(present)`); printing the milestone
        # instead keeps the incentive honest without blocking the merge.
        print("INFO: coverage ledger is empty — every streamer TU is compiled by a *-test target")
    print(f"[coverage] test targets: {', '.join(sorted(n for n, _ in targets))}")
    return not unlisted and not stale


def check_threading_contracts(server_src: str, session_src: str) -> bool:
    ok = True
    receive, _ = extract_fn_compact2(server_src, "void StreamServer::ReceiveLoop(")
    if not receive or "->Close(" in receive or ".join(" in receive:
        print("FAIL: StreamServer::ReceiveLoop must not call Close/join on the receive thread")
        ok = False

    # DisconnectActive: structural, receiver-name agnostic (P1-3). The contract is that
    # Close/OnSessionEnded only ever run *inside* a ScheduleTeardown deferred lambda, and
    # the session is handed out of m_session under the lock first.
    disc, disc_m = extract_fn_compact2(server_src, "void StreamServer::DisconnectActive(")
    regions = _lambda_regions(disc_m)
    if (not disc or "std::move(m_session);" not in disc or not regions
            or not _all_inside(disc, regions, "Close(")
            or not _all_inside(disc, regions, "OnSessionEnded(")
            or disc.find("Close(") < disc.find("ScheduleTeardown(")):
        print("FAIL: DisconnectActive must defer every Close/OnSessionEnded to the teardown queue")
        ok = False

    # HandleHello (R32 P1-6 merged handover task): every Close/OnSessionEnded lives in a
    # ScheduleTeardown region; order std::move(m_session) -> !m_running guard -> (shutdown
    # region) -> publish m_session -> handover region; inside the handover region
    # MarkReplaced precedes Close("replaced"), and OnSessionEnded is gated on a compound
    # condition (the "handover not in effect" latch) — no local variable names are bound.
    hello, hello_m = extract_fn_compact2(server_src, "void StreamServer::HandleHello(")
    regions = _lambda_regions(hello_m)
    if not hello or len(regions) < 2:
        print("FAIL: HandleHello must defer the whole handover to ScheduleTeardown region(s)")
        ok = False
    else:
        prev_move = hello.find("std::move(m_session);")
        guard = hello.find("if(!m_running){")
        publish = re.search(r"m_session=[A-Za-z_]\w*;", hello)
        shutdown_region = next((r for r in regions if 'Close("server_shutdown");' in hello[r[0]:r[1]]), None)
        handover = next((r for r in regions if 'Close("replaced");' in hello[r[0]:r[1]]), None)
        body = hello[handover[0]:handover[1]] if handover else ""
        mark = body.find("MarkReplaced();")
        close = body.find('Close("replaced");')
        ended = body.find("OnSessionEnded(")
        gated = re.search(r"if\([^{}]*&&[^{}]*\)App::Get\(\)\.OnSessionEnded\(", body)
        if (prev_move < 0 or guard < prev_move or not publish or not handover
                or publish.start() > handover[0]
                or (shutdown_region and shutdown_region[0] > handover[0] and shutdown_region[1] > publish.start())
                or mark < 0 or close < mark or ended < close or not gated):
            print("FAIL: HandleHello handover order (publish before post, MarkReplaced->Close->gated OnSessionEnded) broken")
            ok = False
        if not _all_inside(hello, regions, "Close(") or not _all_inside(hello, regions, "OnSessionEnded("):
            print("FAIL: HandleHello must not Close/report-ended the previous session on the receive thread")
            ok = False

    close, _ = extract_fn_compact2(session_src, "void ClientSession::Close(")
    if "wait_for(" not in close or "m_workerDone" not in close or "weak_from_this()" not in close:
        print("FAIL: ClientSession::Close must bound the worker join and keep the session alive")
        ok = False

    # R32 P1-2: Start must reset m_workerDone before spawning the worker (guard swallow).
    start, _ = extract_fn_compact2(session_src, "void ClientSession::Start(")
    wd = start.find("m_workerDone=false;")
    spawn = start.find("m_worker=std::thread(")
    if wd < 0 or spawn < 0 or wd > spawn:
        print("FAIL: ClientSession::Start must clear m_workerDone before spawning the worker thread")
        ok = False

    # StopDesktop: the map is swapped out under the lock and destroyed only via
    # RetireDesktopStreams(std::move(<the local>)); an in-place clear()/erase()/reset()
    # would run destructors on the calling thread (P1-3 rename-safe: no local name bound).
    stop, _ = extract_fn_compact2(session_src, "void ClientSession::StopDesktop(")
    if (not stop or ".swap(m_desktop)" not in stop
            or "RetireDesktopStreams(std::move(" not in stop
            or ".clear(" in stop or ".erase(" in stop or ".reset(" in stop):
        print("FAIL: StopDesktop must retire streams off the calling thread (swap + RetireDesktopStreams(std::move(..)), no inline destruct)")
        ok = False
    return ok


def check_desktop_contracts(desktop_src: str, capture_src: str) -> bool:
    ok = True
    if "ComputeDesktopInitRetryDelayMs(" not in compact(desktop_src) or "SleepMs(500)" in compact(desktop_src):
        print("FAIL: DesktopStream rebuild must use the tested backoff, not a fixed 500 ms retry")
        ok = False
    # R32 P1-6/P2-1: structural replacement for the `returntrue;}returnfalse;` literal.
    # The *final* path loop must: (a) skip non-matching / incomplete paths via continue;,
    # (b) return true on success, (c) never return false or break from inside itself, and
    # (d) leave the function's last return false; after the loop. An early `return false`
    # in the path loop (a matched path without SDR white level aborting the whole scan) is
    # exactly what condition (c) forbids, regardless of surrounding whitespace shape.
    q, qm = extract_fn_compact2(capture_src, "bool QueryMonitorSdrWhiteLevel(")
    if not q:
        print("FAIL: QueryMonitorSdrWhiteLevel not found")
        return False
    loop = qm.rfind("for(")
    body_open = qm.find("{", loop) if loop >= 0 else -1
    body_end = _match_brace(qm, body_open) if body_open >= 0 else -1
    if loop < 0 or body_end < 0:
        print("FAIL: QueryMonitorSdrWhiteLevel lost its final path loop")
        ok = False
    else:
        body = q[body_open:body_end + 1]
        tail = qm.rfind("returnfalse;")
        if ("continue;" not in body or "returntrue;" not in body
                or "returnfalse" in body or "break" in body
                or tail < body_end):
            print("FAIL: QueryMonitorSdrWhiteLevel must continue on a matched path without SDR white level (loop-local contract broken)")
            ok = False
    return ok


def check_layer_contract(reproj_src: str) -> bool:
    fn, _ = extract_fn_compact2(reproj_src, "inline LayerSelectionResult SelectCompositeTargetLayer(")
    ok = (
        bool(fn)
        and "IsUsableLayerPose(" in fn
        and "evaluated[i].originalIndex<evaluated[baseIdx].originalIndex" in fn
        and "evaluated[i].originalIndex>evaluated[baseIdx].originalIndex" not in fn
        and "bestOriginalIndex" not in fn
        and "seq>bestSeq" not in fn
        and "evaluated.back()" not in fn
    )
    if not ok:
        print("FAIL: base layer must be the lowest usable originalIndex (Layer 0 before overlays)")
    return ok


# One mutation per structural contract: the mutated source must be REJECTED. A missing or
# stale (did-not-modify) entry is itself a failure (P2-4: the old conditional registration
# let "orphan_test_not_registered" vanish from the ledger silently).
EXPECTED_MUTATIONS = {
    "orphan_test_not_registered",
    "new_module_without_test_or_allowlist",
    "stale_allowlist_entry",
    "sync_close_on_receive_path",
    "hello_sync_close_not_deferred",
    "hello_sync_ended_not_deferred",
    "hello_close_before_mark_replaced",
    "close_keepalive_removed",
    "stop_desktop_inline_destruct",
    "start_worker_done_reset_removed",
    "fixed_backoff_removed",
    "sdr_white_level_early_return",
    "overlay_preferred_base",
}


def _orphan_mutation(main_src: str):
    # Generic: remove the FIRST registered Test...(); call inside main() so the mutation
    # no longer depends on one specific test name surviving in tools/streamer-tests.
    pos = main_src.find("int main()")
    if pos < 0:
        return None
    m = re.search(r"\n[ \t]*Test\w+[ \t]*\([ \t]*\)[ \t]*;", main_src[pos:])
    if not m:
        return None
    return main_src[:pos + m.start()] + main_src[pos + m.end():]


def main() -> int:
    main_src = MAIN_TESTS.read_text(encoding="utf-8", errors="replace")
    server_src = SERVER.read_text(encoding="utf-8", errors="replace")
    session_src = SESSION.read_text(encoding="utf-8", errors="replace")
    desktop_src = DESKTOP.read_text(encoding="utf-8", errors="replace")
    capture_src = CAPTURE.read_text(encoding="utf-8", errors="replace")
    reproj_src = REPROJ.read_text(encoding="utf-8", errors="replace")

    cpp_list = sorted(p.relative_to(REPO / "pc").as_posix() for p in STREAMER_SRC.rglob("*.cpp"))

    checks = [
        ("test_registration", lambda: check_test_registration(main_src)),
        ("compile_coverage", lambda: check_compile_coverage(CMAKE_FILES, cpp_list, UNCOVERED_ALLOWLIST)),
        ("threading", lambda: check_threading_contracts(server_src, session_src)),
        ("desktop", lambda: check_desktop_contracts(desktop_src, capture_src)),
        ("layer", lambda: check_layer_contract(reproj_src)),
    ]
    ok = True
    for name, fn in checks:
        if not fn():
            print(f"FAIL: contract group '{name}' failed")
            ok = False

    mutation_results = []

    def mutate(replaced: str, original: str, label: str, fn):
        if replaced == original:
            print(f"FAIL: mutation '{label}' needle is stale (did not modify source)")
            mutation_results.append((label, False))  # record label, count as unhandled rejection
            return
        mutation_results.append((label, not fn(replaced)))

    orphan = _orphan_mutation(main_src)
    if orphan is None:
        print("FAIL: mutation 'orphan_test_not_registered' cannot be built (no registered Test call in main())")
        mutation_results.append(("orphan_test_not_registered", False))
    else:
        mutate(orphan, main_src, "orphan_test_not_registered", check_test_registration)
    # (the two ledger mutations take synthetic lists, not source texts — register directly)
    mutation_results.append(("new_module_without_test_or_allowlist",
                             not check_compile_coverage(CMAKE_FILES,
                                                        cpp_list + ["streamer/src/uncovered_new.cpp"],
                                                        UNCOVERED_ALLOWLIST)))
    mutation_results.append(("stale_allowlist_entry",
                             not check_compile_coverage(CMAKE_FILES,
                                                        [c for c in cpp_list if c != "streamer/src/app.cpp"],
                                                        UNCOVERED_ALLOWLIST)))
    mutate(server_src.replace("    if (!s) return;\n", "    if (!s) return;\n    s->Close(reason);\n", 1),
           server_src, "sync_close_on_receive_path", lambda s: check_threading_contracts(s, session_src))
    mutate(server_src.replace("ScheduleTeardown([this, previous, session]() {",
                              'previous->Close("replaced");\n    ScheduleTeardown([this, previous, session]() {', 1),
           server_src, "hello_sync_close_not_deferred", lambda s: check_threading_contracts(s, session_src))
    mutate(server_src.replace("ScheduleTeardown([this, previous, session]() {",
                              'App::Get().OnSessionEnded(nullptr, "replaced");\n    ScheduleTeardown([this, previous, session]() {', 1),
           server_src, "hello_sync_ended_not_deferred", lambda s: check_threading_contracts(s, session_src))
    mutate(server_src.replace("previous->MarkReplaced();", "", 1),
           server_src, "hello_close_before_mark_replaced", lambda s: check_threading_contracts(s, session_src))
    mutate(session_src.replace("std::shared_ptr<ClientSession> selfKeepAlive = weak_from_this().lock();", "", 1),
           session_src, "close_keepalive_removed", lambda s: check_threading_contracts(server_src, s))
    mutate(session_src.replace("RetireDesktopStreams(std::move(old));", "old.clear();", 1),
           session_src, "stop_desktop_inline_destruct", lambda s: check_threading_contracts(server_src, s))
    mutate(session_src.replace("    m_workerDone = false;\n", "", 1),
           session_src, "start_worker_done_reset_removed", lambda s: check_threading_contracts(server_src, s))
    sync_desktop = desktop_src.replace("ComputeDesktopInitRetryDelayMs(uint32_t(failures < 0 ? 0 : failures))", "0", 1)
    mutate(sync_desktop, desktop_src, "fixed_backoff_removed",
           lambda d: check_desktop_contracts(d, capture_src))
    mut_capture = capture_src.replace("        // A matched path", "        return false;\n        // A matched path", 1)
    mutate(mut_capture, capture_src, "sdr_white_level_early_return",
           lambda c: check_desktop_contracts(desktop_src, c))
    mut_reproj = reproj_src.replace("evaluated[i].originalIndex < evaluated[baseIdx].originalIndex",
                                    "evaluated[i].originalIndex > evaluated[baseIdx].originalIndex", 1)
    mutate(mut_reproj, reproj_src, "overlay_preferred_base", check_layer_contract)

    labels = [label for label, _ in mutation_results]
    if set(labels) != EXPECTED_MUTATIONS:
        extra = sorted(set(labels) - EXPECTED_MUTATIONS)
        lost = sorted(EXPECTED_MUTATIONS - set(labels))
        print(f"FAIL: mutation ledger drifted from EXPECTED_MUTATIONS (added={extra}, missing={lost})")
        ok = False
    for label, rejected in mutation_results:
        if not rejected:
            print(f"FAIL: mutation '{label}' was not rejected")
            ok = False

    # Rename-invariance self-tests: renaming the locals the old needles bound on must NOT
    # break the structural checks (P1-3). These are ACCEPT probes: if one starts failing,
    # the check re-bound itself to a variable name and the red line moved.
    accept_probes = [
        ("disconnect_renamed_local", "server",
         server_src
         .replace("    std::shared_ptr<ClientSession> s;\n", "    std::shared_ptr<ClientSession> sess;\n", 1)
         .replace("        s = std::move(m_session);\n", "        sess = std::move(m_session);\n", 1)
         .replace("    if (!s) return;\n", "    if (!sess) return;\n", 1)
         .replace("ScheduleTeardown([s, reason] {\n        s->Close(reason);\n        App::Get().OnSessionEnded(s.get(), reason);",
                  "ScheduleTeardown([sess, reason] {\n        sess->Close(reason);\n        App::Get().OnSessionEnded(sess.get(), reason);", 1)),
        ("hello_renamed_local", "server",
         server_src.replace("auto previous = std::move(m_session);", "auto prior = std::move(m_session);", 1)),
        ("stop_desktop_renamed_local", "session",
         session_src
         .replace("std::map<uint8_t, std::shared_ptr<DesktopStream>> old;\n", "std::map<uint8_t, std::shared_ptr<DesktopStream>> streams;\n", 1)
         .replace("old.swap(m_desktop);", "streams.swap(m_desktop);", 1)
         .replace("if (!old.empty())", "if (!streams.empty())", 1)
         .replace("old.size()", "streams.size()", 1)
         .replace("RetireDesktopStreams(std::move(old));", "RetireDesktopStreams(std::move(streams));", 1)),
    ]
    for label, base, mutated in accept_probes:
        original = server_src if base == "server" else session_src
        if mutated == original:
            print(f"FAIL: rename probe '{label}' needle is stale (did not modify source)")
            ok = False
            continue
        passed = (check_threading_contracts(mutated, session_src) if base == "server"
                  else check_threading_contracts(server_src, mutated))
        if not passed:
            print(f"FAIL: rename probe '{label}' — the structural check binds on a local variable name")
            ok = False

    # Literal-brace self-tests (P2-1): unbalanced braces / quotes inside literals must not
    # truncate extract_fn_compact2, and literal text must survive in the returned slice.
    # compact() removes whitespace *inside* literals too, so the assertions use the
    # space-free forms.
    lit_probe = 'void Fake::Fn() {\n    Log("open { in a string");\n    Log("close } and \\" escaped");\n    char c = \'{\';\n    const int64_t t = 120\'000\'000\'000LL; // odd apostrophe count\n    Done();\n}\n'
    fn_text, _ = extract_fn_compact2(lit_probe, "void Fake::Fn(")
    if "Done();" not in fn_text:
        print("FAIL: literal-brace probe — extract_fn_compact2 truncated at a brace/quote inside a literal")
        ok = False
    if 'Log("close}and\\"escaped");' not in fn_text:
        print("FAIL: literal-brace probe — returned text lost its literal content (mask leaked)")
        ok = False
    # a second function must not be swallowed either (body end must be the REAL closing brace)
    lit_probe2 = lit_probe + 'void Fake::Next() { Other(); }\n'
    fn_text2, _ = extract_fn_compact2(lit_probe2, "void Fake::Next(")
    if fn_text2 != "voidFake::Next(){Other();}":
        print(f"FAIL: literal-brace probe — second function mis-sliced: {fn_text2[:80]!r}")
        ok = False

    if not ok:
        return 1
    print(f"PASS: offline suite contracts ({len(checks)} groups, {len(labels)} mutations rejected, "
          f"{len(accept_probes)} rename probes + 2 literal-brace probes accepted)")
    print(f"Scope: static suite/threading contracts; allowlist has {len(UNCOVERED_ALLOWLIST)} explicit uncovered TUs")
    return 0


if __name__ == "__main__":
    sys.exit(main())
