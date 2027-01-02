"""Static source contracts for RinCast v2.2 diagnostic logging and pre-release edge cases."""
from pathlib import Path
import re
import sys

REPO = Path(__file__).resolve().parent.parent


def resolve_repo_file(*candidates: str) -> Path:
    for rel in candidates:
        p = REPO / rel
        if p.exists():
            return p
    return REPO / candidates[0]


def compact(source: str) -> str:
    stripped = re.sub(r"//[^\n]*|/\*[\s\S]*?\*/", "", source)
    return re.sub(r"\s+", "", stripped)


def section(source: str, start: str, end: str) -> str:
    """Raw text from `start` (inclusive) up to the next `end`, or to the end of the file."""
    first = source.find(start)
    if first < 0:
        return ""
    last = source.find(end, first + len(start))
    return source[first:] if last < 0 else source[first:last]


def logs_its_text(source: str) -> bool:
    """True when a RC_LOG call in `source` names the variable it was given to type: `text` or
    `s`, outside the words of its format string. What the wearer types is never logged."""
    bare = re.sub(r'"(?:[^"\\]|\\.)*"', '""', re.sub(r"//[^\n]*|/\*[\s\S]*?\*/", "", source))
    return any(re.search(r"\b(?:text|s)\b", call) for call in re.findall(r"RC_LOG[A-Z]\([^;]*?\);", bare))


def check_input_diagnostics_pc(injector: str, ime: str, session: str) -> bool:
    # Where the headset's clicks and keys go and what became of them. Said once per session
    # (the route), at every change of "Windows is not taking them" and never in between (the
    # headset keeps clicking while it is refused), at every CaptureHost pipe change, and for the
    # two things that only the service can do. Lines that could repeat with every message or
    # every retry are held back by a time gate; no line names a key or a typed character.
    code = compact(injector)
    blocked = compact(section(injector, "void SetInputBlocked(bool blocked, const char* why) {", "\n}\n"))
    secure = compact(section(injector, "void Text(const std::wstring& text) {", "void TogglePcKeyboard() {"))
    ime_code = compact(ime)
    session_code = compact(session)
    return (
        "InputInjector:inputrefused(%s)" in blocked
        and "InputInjector:inputworksagain(%s)" in blocked
        and "if(g_blocked.exchange(blocked,std::memory_order_relaxed)==blocked)return;" in blocked
        # The single store bypassing SetInputBlocked keeps the flag on only while fresh queued
        # input (or a never-expiring release) still waits; stale batches are pruned on dequeue
        # (P1-2), and a Ctrl+Alt+Del request older than 2 s is dropped with a warning.
        and code.count("g_blocked.store(") == 1
        and "g_blocked.exchange(" in code
        and "if(HasFreshQueuedInput(state->queue,GetTickCount64())){g_blocked.store(true,std::memory_order_relaxed);}"
        in code
        and "PruneStaleBatch(queued,dequeueMs)" in code
        and "SasRequestFresh(sasRequestedMs,GetTickCount64())" in code
        and "InputInjector:CaptureHostpipeclosed(%s);heldkeysandbuttonsarereleased,"
            "inputolderthan0.5squeuedwhilethepipeisdownisdropped,andtheconnectionisretried" in code
        and "InputInjector:dropped%zuinputeventsqueuedwhiletheCaptureHostpipewasdown(oldest%llums)" in code
        and "InputInjector:Ctrl+Alt+Delrequestwasolderthan2s;dropped" in code
        and 'closePipe(false,"thestreamerisstopping");' in code
        and 'closePipe(true,rc::StrFormat("sendinginputfailedwitherr=%lu",err).c_str());' in code
        and "InputInjector:CaptureHostpipeisbackafter%dfailedconnectionattempts" in code
        and "InputInjector:noCaptureHostconnection(%s,err=%lu);untilitisback,windows" in code
        and "if(int(err)==lastConnectLogErr&&lastConnectLogMs!=0&&t-lastConnectLogMs<60000)return;" in code
        and "InputInjector:Ctrl+Alt+Delrequested;sendingitthroughCaptureHost" in code
        and "InputInjector:Ctrl+Alt+DelsentthroughCaptureHost(reply=%u)" in code
        and "InputInjector:Ctrl+Alt+Delwasnotdelivered(theCaptureHostpipefailed,err=%lu)" in code
        and "InputInjector:Ctrl+Alt+Delcannotbesent:CaptureHostisnotavailable" in code
        and "InputInjector:securedesktopisinfront(lockscreenorUACprompt):typingkeybykey" in secure
        and "if(now-prev>=10000&&lastNoteMs.compare_exchange_strong(prev,now,std::memory_order_relaxed)){" in secure
        and not logs_its_text(secure)
        and "InputInjector:RinCastServiceleftitsinputpipebehindbutnoneislistening" in code
        and "Inputmethod:watchingthewindowinfront,every%dms" in ime_code
        and "Inputmethod:nolongerwatchingthewindowinfront" in ime_code
        and "Inputmethod:windowinfrontnow%s%s(layout%04X,conversion=0x%04X)" in ime_code
        and "Inputmethod:cannotreadthewindowinfront(layout%04X,%s);theheadsetkeepsshowing" in ime_code
        and "if(why!=loggedBlindness||now-loggedBlindnessMs>=kBlindReminderMs){" in ime_code
        and "Inputmethod:theheadsetaskedtoswitchthewindowinfrontover(layout%04X,keys%s)" in ime_code
        and "Inputmethod:theheadsetaskedtoswitch,butnowindowisinfront" in ime_code
        and "Inputrouteforthisheadset:desktopinput%s;thestreamer%sasadministrator;CaptureHost%s" in session_code
        and "Input:desktopinputforthisheadsetturned%s" in session_code
        and "Input:theheadsetsent'%s',butdesktopinputisturnedoffonthisPC;nothingreachedWindows" in session_code
        and "if(now-prev<5000||!lastNoteMs.compare_exchange_strong(prev,now,std::memory_order_relaxed))return;"
        in session_code
    )


def check_sound_diagnostics_pc(audio: str, pc_app: str, session: str) -> bool:
    # Every ten-second audio line carries the level of what actually went out, kept whether or
    # not a meter is open: how "silent", "far too quiet" and "distorted" are told apart from a
    # headset that plays nothing. New fields sit at the end of the lines, after the old ones.
    code = compact(audio)
    loop = compact(section(pc_app, "void App::AudioMeterLoop() {", "void App::OnSessionStarted("))
    session_code = compact(session)
    return (
        "capInt=%.2f/%.2fmstimeouts=%llulevel=%sdBFSclip=%llu" in code
        and "red=%llu/%lluurun=%llulevel=%sdBFS" in code
        and code.count("limited=%llu") == 1
        and code.count("levelWindow.Add(") == 2
        and code.count("levelWindow.PeakDbText().c_str()") == 2
        and code.count("levelWindow.Reset();") == 2
        and "levelWindow.Add(framePeak,frameAtFullScale);" in code
        and "levelWindow.Add(windowPeak,windowLimited);" in code
        and "Audiolevels:theAudiopageopenedthelivemeters(readoutevery%dms)" in loop
        and "Audiolevels:livemetersclosedafter%.1fs" in loop
        and "Headsetsoundsettings:PCsoundtotheheadset=%d,headsetmicrophonetothisPC=%d," in session_code
        and 'logFloat("micVolume",before.micVolume,after.micVolume);' in session_code
        and 'logBool("micMonitor",before.micMonitor,after.micMonitor);' in session_code
        and 'logFloat("micNoiseStrength",before.micNoiseStrength,after.micNoiseStrength);' in session_code
    )


def check_feature_diagnostics_headset(
    keyboard: str, hmd_app: str, screens: str, xr_input: str, hand_switch: str, audio: str, level_text: str,
) -> bool:
    # The headset's own record of what it did with the wearer's input and sound, and why its
    # hands changed between controller and bare hand. Shortcut names are logged, typed text
    # never; the three ten-second lines end in the level that went out.
    kb = compact(keyboard)
    app = compact(hmd_app)
    scr = compact(screens)
    xr = compact(xr_input)
    policy = compact(hand_switch)
    au = compact(audio)
    return (
        "Keyboard:askedthePCtoswitchitsinputmethod" in kb
        and "Keyboard:thePC'sinputmethodisnow%s,was%s(barbadge'%s')" in kb
        and "Keyboard:shortcut%ssenttothePC(%dkeys)" in kb
        and "Keyboard:shortcutCtrl+%csenttothePC" in kb
        and not logs_its_text(section(keyboard, "void Keyboard::TypeText(const std::string& s) {", "void Keyboard::Press("))
        and "Keyboard:askedthePCtoshoworhideitstouchkeyboard" in app
        # Typing reaches the PC from this one line, and it stays without a log of its own.
        and 'voidApp::SendText(conststd::string&text){m_client.SendControl({{"type",rc::msg::kText},{"text",text}});}'
        in app
        and "VRoverlay:headsetmicrophoneturned%s" in scr
        and "OpenXR%shand:thebarehandtakesover,after%.2fsoftrackedhand%s" in xr
        and "OpenXR%shand:backonthecontroller(%s)" in xr
        and "OpenXR%shand:itscontrollercamebackwithin%.1fsofthehandtakingover(aflap)" in xr
        and xr.count("NoteHandSwitch(i,sample);") == 2
        and xr.count("m_handSwitch[i].Evaluate(sample);") == 2
        and "inlineconstchar*HandModeLeftBecause(" in policy
        and "inlineHandSwitchNoteDescribeHandSwitchChange(" in policy
        and "urun=%llulevel=%sdBFS" in au
        and "dropPkts=%lludropFrames=%llu%slevel=%sdBFS" in au
        and "rn=%dvad=%.2frnGainDb=%.1fagc=%.2fagcAuto=%d" in au
        and au.count("NoteOutputLevel(stereoOut,frames);") == 2
        and au.count("PeakDbText(levelPeak,levelText,sizeof(levelText))") == 3
        and "m_diagLevelPeak.exchange(0,std::memory_order_relaxed)" in au
        and 'if(peak16<=0){std::snprintf(text,size,"-inf");' in compact(level_text)
    )


def check_headset_diagnostics(xr_loader: str, xr_ctx: str, xr_input: str, dec: str, client: str, hmd_app: str) -> bool:
    rx_diag_emit_raw = section(client, "if (emitRxDiag) {", "std::lock_guard lock(m_mutex);")
    rx_diag_emit = compact(rx_diag_emit_raw)
    return (
        "dladdr(reinterpret_cast<void*>(xrGetInstanceProcAddr)" in xr_loader
        and "Cylinder=%d RefreshRate=%d Passthrough=%d HandTracking=%d HandAim=%d EyeGaze=%d GenericCtrl=%d" in xr_ctx
        and "OpenXR blend modes: supported=[%s] default=%s passthrough=%s" in xr_ctx
        and "if (!getReqs)" in xr_ctx
        and "OpenXR interaction profile (%s): %s -> %s" in xr_input
        and "OpenXR xrSyncActions: %s -> %s (focused=%d running=%d)" in xr_input
        and "OpenXR hand[%s] state: active=%d isHand=%d aimValid=%d gripValid=%d ctrlProfile=%d handProfile=%d profile=%s" in xr_input
        and "Skipping ext/hand_interaction_ext on legacy PICO loader (HandAim=0)" in xr_input
        and "OpenXR event: interaction profile changed" in xr_ctx
        and "Input rays: mode=%d focused=%d uiActive=%d desktopInput=%d drag=%d" in hmd_app
        and "Tier %d failed, falling back to Tier %d" in dec
        and "keys=[%s]" in dec
        and "Handshake start: path=%s" in client
        and "Handshake rejected by %s (path=%s, reason=%s)" in client
        and "std::max<uint32_t>(1u, uint32_t(double(rxDiagFramesLost) / rxDiagSecs + 0.5))" in rx_diag_emit_raw
        and "rxDiagQueueSamples ? (rxDiagQueueMs / rxDiagQueueSamples) : 0.0" in rx_diag_emit_raw
        and "constuint32_tfragTotal=rxDiagFragRecv+rxDiagFragRecovered+rxDiagFragLost;" in rx_diag_emit
        and "constdoublelossPct=fragTotal?double(rxDiagFragLost)*100.0/fragTotal:0.0;" in rx_diag_emit
        and '"rc vr rx 1s: %.1f Mbps in, loss %.1f%% (%u frags lost of %u, FEC recovered %u), "' in rx_diag_emit_raw
        and '"%u frames lost/s, queue %.1f ms, decode %.1f ms, net spread %.1f ms, total latency %.1f ms, "' in rx_diag_emit_raw
        and '"delayBase %s ms"' in rx_diag_emit_raw
        and "double(rxDiagBytes)*8.0/rxDiagSecs/1e6,lossPct,rxDiagFragLost,fragTotal,rxDiagFragRecovered,"
            "framesLostRate,queueAvgMs,decodeAvgMs,networkAvgMs,latencyAvgMs,baseBuf" in rx_diag_emit
        and "m_rxDiag" not in rx_diag_emit
        and 'if (key == "passthrough") return t;' in hmd_app
        and "Device summary: manufacturer=" in hmd_app
        and "safeErr.find('?')" in hmd_app
        and hmd_app.count("SendControl(SettingsUpdateForPc());") == 4
    )


def check_pc_diagnostics_and_guards(
    gpu: str, pc_app: str, util: str, session: str, vr_stream: str, desktop_stream: str,
    nvenc: str, amf: str, mf: str, capture: str, audio: str, bridge: str, steamvr: str,
) -> bool:
    return (
        "GPU[%u]: '%s' vendor=0x%04X luid=%08lx:%08lx vram=%lluMB software=%d" in gpu
        and "CloseStreamerLog();" in pc_app.split("void App::Shutdown()", 1)[1]
        and "if (waitRes == WAIT_OBJECT_0) GetExitCodeProcess(pi.hProcess, &code);" in util
        and "if (len == 0 || len >= MAX_PATH) return {};" in (util + pc_app)
        and "Desktop monitor %s (%s): %dx%d rot=%d adapterLuid=%08lx:%08lx backend=%s codec=%s%s" in session
        and "VR stream: encoder backend=%s codec=%s%s" in session
        and "D3D11 device removed (0x%08lX)" in vr_stream
        and "D3D11 device removed (0x%08lX)" in desktop_stream
        and "[RPI=%d slices=%d split=%d engines=%d]" in nvenc
        and "[accel=%s fmt=%s slices=%d]" in amf
        and "MFT_FRIENDLY_NAME_Attribute" in mf
        and "luidMatch=%d" in mf
        and "m_cursorInvert.Reset();" in capture
        and "Audio loopback endpoint invalidated/lost" in audio
        and "Microphone playback started on" in audio
        and "Microphone endpoint invalidated/lost" in audio
        and "m_device.Reset();" in bridge.split("void VrBridgeHost::Stop()", 1)[1]
        and "fs::exists(RinCastManifest(), ec)" in steamvr
        and "fs::exists(manifest, ec)" in steamvr
    )


def check_steamvr_blackscreen_diagnostics(driver: str, session: str, hmd_app: str) -> bool:
    drv = compact(driver)
    no_layer = compact(section(driver, "if (layers.empty()) {", "rcvr::BridgeClient* bridge ="))
    present = compact(section(driver, "void Present(vr::SharedTextureHandle_t syncTexture) override {", "struct FrameCounts {"))
    swap_set = compact(section(driver, "void CreateSwapTextureSet(", "void DestroySwapTextureSet("))
    notify = compact(section(session, "void ClientSession::NotifyVrState(", "void ClientSession::UpdateAudio("))
    enter_mode = compact(section(hmd_app, "void App::EnterMode(Mode m) {", "switch (m) {"))
    handle_vr = compact(section(hmd_app, "} else if (type == rc::msg::kVrState) {", "} else if (type == rc::msg::kGames) {"))
    return (
        "textureSets=%zu" in no_layer
        and "5'000'000'000LL" in no_layer
        and "histSeq=%llu" in present
        and "histPos=%.2f,%.2f,%.2f" in present
        and 'if(!desc||!device){LogEvery5s("CreateSwapTextureSetrejected:' in swap_set
        and "td.SampleDesc.Count>1" in swap_set
        and 'Log("HMDenteredSteamVRstandby");' in drv
        and 'Log("ProviderenteredSteamVRstandby(' in drv
        and 'Log("ProviderleftSteamVRstandby(' in drv
        and 'RC_LOGI("VRstate:%s->%s(' in notify
        and "vrState=%s" in enter_mode
        and "hasFrame=%d" in enter_mode
        and "noPic=%.1fs" in enter_mode
        and "if(m_vrState!=prevVrState){" in handle_vr
        and 'RC_LOGI("VRstatesync:%s->%s(' in handle_vr
    )


def main() -> int:
    xr_loader = resolve_repo_file("headset/app/src/main/cpp/xr/xr_loader.cpp").read_text("utf-8")
    xr_ctx = resolve_repo_file("headset/app/src/main/cpp/xr/xr_context.cpp").read_text("utf-8")
    xr_input = resolve_repo_file("headset/app/src/main/cpp/xr/xr_input.cpp").read_text("utf-8")
    dec = resolve_repo_file("headset/app/src/main/cpp/media/video_decoder.cpp").read_text("utf-8")
    client = resolve_repo_file("headset/app/src/main/cpp/net/stream_client.cpp").read_text("utf-8")
    hmd_app = resolve_repo_file("headset/app/src/main/cpp/app/app.cpp").read_text("utf-8")

    gpu = resolve_repo_file("pc/streamer/src/gpu.cpp").read_text("utf-8")
    pc_app = resolve_repo_file("pc/streamer/src/app.cpp").read_text("utf-8")
    util = resolve_repo_file("pc/streamer/src/util.cpp").read_text("utf-8")
    session = resolve_repo_file("pc/streamer/src/session/client_session.cpp").read_text("utf-8")
    vr_stream = resolve_repo_file("pc/streamer/src/stream/vr_stream.cpp").read_text("utf-8")
    desktop_stream = resolve_repo_file("pc/streamer/src/stream/desktop_stream.cpp").read_text("utf-8")
    nvenc = resolve_repo_file("pc/streamer/src/encode/nvenc_encoder.cpp").read_text("utf-8")
    amf = resolve_repo_file("pc/streamer/src/encode/amf_encoder.cpp").read_text("utf-8")
    mf = resolve_repo_file("pc/streamer/src/encode/mf_encoder.cpp").read_text("utf-8")
    capture = resolve_repo_file(
        "pc/streamer/src/capture/desktop_capture.cpp",
        "pc/streamer/src/stream/desktop_capture.cpp",
        "pc/streamer/src/desktop/desktop_capture.cpp",
    ).read_text("utf-8")
    audio = resolve_repo_file("pc/streamer/src/audio/audio.cpp").read_text("utf-8")
    bridge = resolve_repo_file("pc/streamer/src/vr/vr_bridge_host.cpp").read_text("utf-8")
    steamvr = resolve_repo_file("pc/streamer/src/vr/steamvr.cpp").read_text("utf-8")
    driver = resolve_repo_file("pc/driver-openvr/src/driver.cpp").read_text("utf-8")

    # What the features of this branch added, and the lines that say what became of them.
    injector = resolve_repo_file("pc/streamer/src/input/input_injector.cpp").read_text("utf-8")
    ime = resolve_repo_file("pc/streamer/src/input/ime_state.cpp").read_text("utf-8")
    keyboard = resolve_repo_file("headset/app/src/main/cpp/keyboard/keyboard.cpp").read_text("utf-8")
    screens = resolve_repo_file("headset/app/src/main/cpp/app/screens.cpp").read_text("utf-8")
    xr_input_src = resolve_repo_file("headset/app/src/main/cpp/xr/xr_input.cpp").read_text("utf-8")
    hand_switch = resolve_repo_file("headset/app/src/main/cpp/xr/hand_switch_policy.h").read_text("utf-8")
    headset_audio = resolve_repo_file("headset/app/src/main/cpp/media/audio.cpp").read_text("utf-8")
    level_text = resolve_repo_file("headset/app/src/main/cpp/media/audio_level.h").read_text("utf-8")

    if not check_headset_diagnostics(xr_loader, xr_ctx, xr_input, dec, client, hmd_app):
        print("FAIL: headset diagnostic logging contract failed")
        return 1
    if not check_pc_diagnostics_and_guards(
        gpu, pc_app, util, session, vr_stream, desktop_stream,
        nvenc, amf, mf, capture, audio, bridge, steamvr,
    ):
        print("FAIL: PC diagnostic logging / edge-case contract failed")
        return 1
    if not check_input_diagnostics_pc(injector, ime, session):
        print("FAIL: PC input (route, refused, CaptureHost, input method) logging contract failed")
        return 1
    if not check_sound_diagnostics_pc(audio, pc_app, session):
        print("FAIL: PC sound (ten-second levels, meters, headset sound settings) logging contract failed")
        return 1
    if not check_feature_diagnostics_headset(keyboard, hmd_app, screens, xr_input_src, hand_switch, headset_audio,
                                             level_text):
        print("FAIL: headset feature (keyboard, overlay, hands, sound levels) logging contract failed")
        return 1
    if not check_steamvr_blackscreen_diagnostics(driver, session, hmd_app):
        print("FAIL: SteamVR black-screen diagnostic logging contract failed")
        return 1

    # Negative-mutation checks
    assert not check_headset_diagnostics(
        xr_loader, xr_ctx, xr_input, dec, client, hmd_app.replace("safeErr.find('?')", "std::string::npos", 1)
    )
    assert not check_headset_diagnostics(
        xr_loader, xr_ctx, xr_input.replace("OpenXR xrSyncActions: %s -> %s (focused=%d running=%d)", "", 1),
        dec, client, hmd_app
    )
    assert not check_headset_diagnostics(
        xr_loader, xr_ctx, xr_input, dec, client,
        hmd_app.replace("Input rays: mode=%d focused=%d uiActive=%d desktopInput=%d drag=%d", "", 1)
    )
    assert not check_headset_diagnostics(
        xr_loader, xr_ctx, xr_input, dec,
        client.replace("std::max<uint32_t>(1u, uint32_t(double(rxDiagFramesLost) / rxDiagSecs + 0.5))",
                       "uint32_t(double(rxDiagFramesLost) / rxDiagSecs)", 1),
        hmd_app,
    )
    assert not check_headset_diagnostics(
        xr_loader, xr_ctx, xr_input, dec,
        client.replace("rxDiagQueueSamples ? (rxDiagQueueMs / rxDiagQueueSamples) : 0.0",
                       "rxDiagQueueMs / n", 1),
        hmd_app,
    )
    assert not check_headset_diagnostics(
        xr_loader, xr_ctx, xr_input, dec, client,
        hmd_app.replace('if (key == "passthrough") return t;', "", 1),
    )
    assert not check_pc_diagnostics_and_guards(
        gpu, pc_app, util, session, vr_stream, desktop_stream,
        nvenc, amf, mf, capture, audio, bridge.replace("m_device.Reset();", "", 1), steamvr,
    )
    assert not check_pc_diagnostics_and_guards(
        gpu, pc_app, util, session, vr_stream, desktop_stream,
        nvenc, amf, mf, capture, audio, bridge,
        steamvr.replace("fs::exists(RinCastManifest(), ec)", "fs::exists(RinCastManifest())", 1),
    )

    # The lines added with this branch's features: one mutation per thing a log must still say
    # when something goes wrong, plus the rules every one of them keeps (a gate on the lines
    # that could repeat with every message, and never a typed character).
    def rejected(label: str, mutated: str, original: str, check) -> None:
        assert mutated != original, f"mutation '{label}' did not modify source (stale needle)"
        assert not check(mutated), f"mutation '{label}' was not rejected"

    input_pc = lambda src_injector, src_ime, src_session: check_input_diagnostics_pc(
        src_injector, src_ime, src_session
    )
    sound_pc = lambda src_audio, src_app, src_session: check_sound_diagnostics_pc(
        src_audio, src_app, src_session
    )
    headset = lambda *src: check_feature_diagnostics_headset(*src)
    steamvr_diag = lambda src_driver, src_session, src_app: check_steamvr_blackscreen_diagnostics(src_driver, src_session, src_app)

    mutations = [
        ("input:refusal_not_logged",
         injector.replace('RC_LOGW("InputInjector: input refused (%s)", why);', "", 1), injector,
         lambda s: input_pc(s, ime, session)),
        ("input:refusal_logged_per_message",
         injector.replace("if (g_blocked.exchange(blocked, std::memory_order_relaxed) == blocked) return;",
                          "g_blocked.exchange(blocked, std::memory_order_relaxed);", 1), injector,
         lambda s: input_pc(s, ime, session)),
        ("input:secure_desktop_note_ungated",
         injector.replace("if (now - prev >= 10000 && lastNoteMs.compare_exchange_strong",
                          "if (lastNoteMs.compare_exchange_strong", 1), injector,
         lambda s: input_pc(s, ime, session)),
        ("input:typed_text_logged",
         injector.replace("const bool useVirtualKeys = IsSecureInputDesktopActive();",
                          'const bool useVirtualKeys = IsSecureInputDesktopActive();\n'
                          '    RC_LOGI("typing %d chars", int(text.size()));', 1), injector,
         lambda s: input_pc(s, ime, session)),
        ("input:sas_result_not_logged",
         injector.replace('RC_LOGI("InputInjector: Ctrl+Alt+Del sent through CaptureHost (reply=%u)", sasReply);',
                          "", 1), injector,
         lambda s: input_pc(s, ime, session)),
        ("input:stale_queue_not_pruned",
         injector.replace("PrunedInputBatch pruned = PruneStaleBatch(queued, dequeueMs);",
                          "PrunedInputBatch pruned; pruned.inputs = queued.inputs;", 1),
         injector, lambda s: input_pc(s, ime, session)),
        ("input:stale_drop_not_logged",
         injector.replace('"InputInjector: dropped %zu input events queued while the CaptureHost pipe was down (oldest %llu ms)"',
                          '"InputInjector: dropped %zu stale events (oldest %llu ms)"', 1),
         injector, lambda s: input_pc(s, ime, session)),
        ("input:sas_stale_not_logged",
         injector.replace('RC_LOGW("InputInjector: Ctrl+Alt+Del request was older than 2 s; dropped");', "", 1),
         injector, lambda s: input_pc(s, ime, session)),
        ("input:blocked_store_unguarded",
         injector.replace("if (HasFreshQueuedInput(state->queue, GetTickCount64())) {\n"
                          "                        g_blocked.store(true, std::memory_order_relaxed);\n"
                          "                    }",
                          "g_blocked.store(true, std::memory_order_relaxed);", 1),
         injector, lambda s: input_pc(s, ime, session)),
        ("input:ime_unreadable_window_without_cause",
         ime.replace('RC_LOGI("Input method: cannot read the window in front (layout %04X, %s); the headset keeps showing "',
                     'RC_LOGI("Input method: cannot read the window in front (layout %04X); the headset keeps showing "', 1),
         ime, lambda s: input_pc(injector, s, session)),
        ("input:session_route_not_logged",
         session.replace('RC_LOGI("Input route for this headset: desktop input %s; the streamer %s as administrator; '
                         'CaptureHost %s",', 'RC_LOGI("Input route:",', 1),
         session, lambda s: input_pc(injector, ime, s)),
        ("input:refused_input_note_ungated",
         session.replace("if (now - prev < 5000 || !lastNoteMs.compare_exchange_strong",
                         "if (!lastNoteMs.compare_exchange_strong", 1),
         session, lambda s: input_pc(injector, ime, s)),
        ("sound:speaker_level_dropped",
         audio.replace('"capInt=%.2f/%.2fms timeouts=%llu level=%s dBFS clip=%llu",',
                       '"capInt=%.2f/%.2fms timeouts=%llu",', 1),
         audio, lambda s: sound_pc(s, pc_app, session)),
        ("sound:speaker_level_not_measured",
         audio.replace("levelWindow.Add(framePeak, frameAtFullScale);", "", 1),
         audio, lambda s: sound_pc(s, pc_app, session)),
        ("sound:microphone_level_dropped",
         audio.replace('"MicPlayer 10s: bufMs=%d targetMs=%d driftSmooth=%d red=%llu/%llu urun=%llu level=%s dBFS "',
                       '"MicPlayer 10s: bufMs=%d targetMs=%d driftSmooth=%d red=%llu/%llu urun=%llu"', 1),
         audio, lambda s: sound_pc(s, pc_app, session)),
        ("sound:meter_close_not_logged",
         pc_app.replace('RC_LOGI("Audio levels: live meters closed after %.1f s", double(rc::NowNs() - startedNs) / 1e9);',
                        "", 1),
         pc_app, lambda s: sound_pc(audio, s, session)),
        ("headset:shortcut_not_logged",
         keyboard.replace('RC_LOGI("Keyboard: shortcut %s sent to the PC (%d keys)", a.c_str(), comboLen);', "", 1),
         keyboard, lambda s: headset(s, hmd_app, screens, xr_input_src, hand_switch, headset_audio, level_text)),
        ("headset:typed_text_logged",
         keyboard.replace("void Keyboard::TypeText(const std::string& s) {\n",
                          'void Keyboard::TypeText(const std::string& s) {\n    RC_LOGI("typed %zu", s.size());\n',
                          1),
         keyboard, lambda s: headset(s, hmd_app, screens, xr_input_src, hand_switch, headset_audio, level_text)),
        ("headset:hand_change_noted_on_one_path_only",
         xr_input_src.replace(
             "const HandSwitchDecision decision = m_handSwitch[i].Evaluate(sample);\n        NoteHandSwitch(i, sample);",
             "const HandSwitchDecision decision = m_handSwitch[i].Evaluate(sample);", 1),
         xr_input_src,
         lambda s: headset(keyboard, hmd_app, screens, s, hand_switch, headset_audio, level_text)),
        ("headset:microphone_level_dropped",
         headset_audio.replace('"dropPkts=%llu dropFrames=%llu %s level=%s dBFS",',
                               '"dropPkts=%llu dropFrames=%llu %s",', 1),
         headset_audio,
         lambda s: headset(keyboard, hmd_app, screens, xr_input_src, hand_switch, s, level_text)),
        ("headset:rnnoise_diag_dropped",
         headset_audio.replace('"MicCapture 10s: ns2=%d ns2GainDb=%.1f ns2Sp=%.2f rn=%d vad=%.2f rnGainDb=%.1f agc=%.2f agcAuto=%d",',
                               '"MicCapture 10s: ns2=%d ns2GainDb=%.1f ns2Sp=%.2f rn=%d vad=%.2f rnGainDb=%.1f",', 1),
         headset_audio,
         lambda s: headset(keyboard, hmd_app, screens, xr_input_src, hand_switch, s, level_text)),
        ("headset:text_to_pc_logged",
         hmd_app.replace("void App::SendText(const std::string& text) { m_client.SendControl(",
                         'void App::SendText(const std::string& text) { RC_LOGI("%s", text.c_str()); '
                         'm_client.SendControl(', 1),
         hmd_app, lambda s: headset(keyboard, s, screens, xr_input_src, hand_switch, headset_audio, level_text)),
        ("driver:no_layer_log_drops_texture_sets",
         driver.replace("(%u times; textureSets=%zu, sync=%d)", "(%u times)", 1),
         driver, lambda s: steamvr_diag(s, session, hmd_app)),
        ("driver:no_layer_log_drops_5s_throttle",
         driver.replace("if (!lastNoLayerLogNs || nowNs - lastNoLayerLogNs >= 5'000'000'000LL) {", "if (true) {", 1),
         driver, lambda s: steamvr_diag(s, session, hmd_app)),
        ("driver:tracking_mismatch_drops_hist_fields",
         driver.replace("pos=%.2f,%.2f,%.2f, histSeq=%llu, histValid=%d, histPos=%.2f,%.2f,%.2f)",
                        "pos=%.2f,%.2f,%.2f)", 1),
         driver, lambda s: steamvr_diag(s, session, hmd_app)),
        ("driver:create_swap_texture_set_silent_early_return",
         driver.replace(
             '        if (!desc || !device) {\n'
             '            LogEvery5s("CreateSwapTextureSet rejected: missing desc or graphics device");\n'
             '            return;\n'
             '        }',
             "        if (!desc || !device) return;", 1),
         driver, lambda s: steamvr_diag(s, session, hmd_app)),
        ("session:notify_vr_state_not_logged",
         session.replace('    RC_LOGI("VR state: %s -> %s (raw=%s, producer=%s)", prevState.c_str(), effective.c_str(), state.c_str(),\n            producer.c_str());', "", 1),
         session, lambda s: steamvr_diag(driver, s, hmd_app)),
        ("headset:enter_mode_drops_vr_diag",
         hmd_app.replace(
             '    RC_LOGI("Mode %d -> %d (vrState=%s hasFrame=%d noPic=%.1fs modeTime=%.1fs)", int(m_mode), int(m),\n'
             '            m_vrState.c_str(), int(m_vrHasFrame), m_vrNoPicture, m_modeTime);',
             '    RC_LOGI("Mode %d -> %d", int(m_mode), int(m));', 1),
         hmd_app, lambda s: steamvr_diag(driver, session, s)),
        ("headset:vr_state_sync_not_logged",
         hmd_app.replace(
             '        if (m_vrState != prevVrState) {\n'
             '            RC_LOGI("VR state sync: %s -> %s (producer=%s, mode=%d, hasFrame=%d)", prevVrState.c_str(),\n'
             '                    m_vrState.c_str(), m_vrProducer.c_str(), int(m_mode), int(m_vrHasFrame));\n'
             '        }', "", 1),
         hmd_app, lambda s: steamvr_diag(driver, session, s)),
        ("headset:rx_diag_log_reads_member",
         client.replace("double(rxDiagBytes) * 8.0 / rxDiagSecs / 1e6",
                        "double(m_rxDiagBytes) * 8.0 / rxDiagSecs / 1e6", 1),
         client, lambda s: check_headset_diagnostics(xr_loader, xr_ctx, xr_input, dec, s, hmd_app)),
        ("headset:rx_diag_log_format_changed",
         client.replace('"rc vr rx 1s: %.1f Mbps in, loss %.1f%% (%u frags lost of %u, FEC recovered %u), "',
                        '"rc vr rx 1s: %.1f Mbps, loss %.1f%% (%u/%u, %u), "', 1),
         client, lambda s: check_headset_diagnostics(xr_loader, xr_ctx, xr_input, dec, s, hmd_app)),
    ]
    for label, mutated, original, check in mutations:
        rejected(label, mutated, original, check)

    print("PASS: RinCast v2.2 diagnostic logging & edge-case contracts enforced "
          f"(8 negative mutations rejected, plus {len(mutations)} for the input, sound and hand lines)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

