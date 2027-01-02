"""Static source contracts for PC streamer runtime lifecycle, concurrency,
GPU/encoder safety, and latency/quality invariants.
"""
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


APP = resolve_repo_file("pc/streamer/src/app.cpp")
STREAM_SERVER = resolve_repo_file("pc/streamer/src/net/stream_server.cpp")
CLIENT_SESSION = resolve_repo_file("pc/streamer/src/session/client_session.cpp")
VIDEO_SENDER = resolve_repo_file("pc/streamer/src/stream/video_sender.cpp", "pc/streamer/src/net/video_sender.cpp")
STREAM_CONFIG = resolve_repo_file("pc/streamer/src/stream/stream_config.h")
VR_STREAM = resolve_repo_file("pc/streamer/src/stream/vr_stream.cpp")
DESKTOP_STREAM = resolve_repo_file("pc/streamer/src/stream/desktop_stream.cpp")
NVENC = resolve_repo_file("pc/streamer/src/encode/nvenc_encoder.cpp")
ENCODER_H = resolve_repo_file("pc/streamer/src/encode/encoder.h")
ENCODER_CPP = resolve_repo_file("pc/streamer/src/encode/encoder.cpp")
AMF = resolve_repo_file("pc/streamer/src/encode/amf_encoder.cpp")
MF = resolve_repo_file("pc/streamer/src/encode/mf_encoder.cpp")
FOVEATOR = resolve_repo_file("pc/streamer/src/stream/foveator.cpp")
COLOR_CONVERT = resolve_repo_file("pc/streamer/src/encode/color_convert.cpp")
DESKTOP_CAPTURE = resolve_repo_file(
    "pc/streamer/src/capture/desktop_capture.cpp",
    "pc/streamer/src/stream/desktop_capture.cpp",
    "pc/streamer/src/desktop/desktop_capture.cpp",
)
DESKTOP_CAPTURE_H = resolve_repo_file("pc/streamer/src/capture/desktop_capture.h")
REMOTE_DESKTOP_CAPTURE = resolve_repo_file("pc/streamer/src/capture/remote_desktop_capture.cpp")
REMOTE_DESKTOP_CAPTURE_H = resolve_repo_file("pc/streamer/src/capture/remote_desktop_capture.h")
AUDIO = resolve_repo_file("pc/streamer/src/audio/audio.cpp")
IME_STATE = resolve_repo_file("pc/streamer/src/input/ime_state.cpp")
DRIVER = resolve_repo_file("pc/driver-openvr/src/driver.cpp")
VIDEO_TRANSPORT = resolve_repo_file("shared/src/video_transport.cpp")
SETUP = resolve_repo_file("pc/installer/setup/setup.cpp")
HTTP = resolve_repo_file("pc/streamer/src/net/http.cpp")
FIREWALL = resolve_repo_file("pc/streamer/src/net/firewall.cpp")
CLOUD_CLIENT = resolve_repo_file("pc/streamer/src/cloud/cloud_client.cpp")
PORT_MAPPER = resolve_repo_file("pc/streamer/src/net/port_mapper.cpp")
BRIDGE_HOST = resolve_repo_file("pc/streamer/src/vr/vr_bridge_host.cpp")
AUDIO_H = resolve_repo_file("pc/streamer/src/audio/audio.h")
HEADSET_APP_MAIN = resolve_repo_file("headset/app/src/main/cpp/app/app.cpp")
HEADSET_XR_INPUT = resolve_repo_file("headset/app/src/main/cpp/xr/xr_input.cpp")
HEADSET_FILE_LOG = resolve_repo_file("headset/app/src/main/cpp/app/file_log.cpp")
STREAM_CLIENT_HMD = resolve_repo_file("headset/app/src/main/cpp/net/stream_client.cpp")
SERVICE_MAIN = resolve_repo_file("pc/service/main.cpp")
CAPTURE_HOST_MAIN = resolve_repo_file("pc/capture-host/main.cpp")
INPUT_PIPE_SERVER = resolve_repo_file("pc/capture-host/input_pipe_server.cpp")
OSC_EYE_RECEIVER = resolve_repo_file("pc/streamer/src/vr/osc_eye_receiver.cpp")
STREAMER_MAIN = resolve_repo_file("pc/streamer/src/main.cpp")


def compact(source: str) -> str:
    stripped = re.sub(r"//[^\n]*|/\*[\s\S]*?\*/", "", source)
    return re.sub(r"\s+", "", stripped)


def extract_function(source: str, signature: str) -> str:
    idx = source.find(signature)
    if idx < 0:
        return ""
    open_brace = source.find("{", idx)
    if open_brace < 0:
        return ""
    depth = 0
    for i in range(open_brace, len(source)):
        ch = source[i]
        if ch == "{":
            depth += 1
        elif ch == "}":
            depth -= 1
            if depth == 0:
                return source[idx:i + 1]
    return ""


def check_app_shutdown_order(app_src: str) -> bool:
    fn = compact(extract_function(app_src, "void App::Shutdown()"))
    server_pos = fn.find("m_server.Stop();")
    bridge_pos = fn.find("m_bridge.Stop();")
    return server_pos >= 0 and bridge_pos > server_pos


def check_stream_server_handle_hello(server_src: str) -> bool:
    # R32 P1-6 (FIX_R32_TS_THREADS_20261222): the old shape queued two tasks (close the previous
    # session, then report the end) and published m_session after posting. The merged handover task
    # inverts that, and the contract follows the new invariant:
    #   1. m_session is published BEFORE the handover is posted, so the queued task can tell a
    #      completed handover (live) from a superseded one;
    #   2. the !m_running early exit is queued on its own (a real disconnect, reported), still off
    #      the receive thread;
    #   3. inside the handover task: MarkReplaced precedes Close("replaced"), and OnSessionEnded for
    #      the previous session fires ONLY when the handover did not take effect (!live).
    # Anchors use member names (m_session/m_running), method names and the protocol reason strings,
    # which are stable across local-variable renames; a raw local name (previous/session) is never
    # a needle. Order-only regressions (publish after Post, report before mark) are what catches.
    fn = compact(extract_function(server_src, "void StreamServer::HandleHello("))
    prev_move = fn.find("std::move(m_session);")
    guard = fn.find("if(!m_running){")
    shutdown = fn.find('Close("server_shutdown");')
    publish = fn.find("m_session=session;")
    handover = fn.find("ScheduleTeardown(", publish)
    mark = fn.find("MarkReplaced();", handover)
    prev_close = fn.find('Close("replaced");', mark)
    prev_ended = fn.find('&&!live&&!ActiveSession())App::Get().OnSessionEnded(', prev_close)
    return (
        prev_move >= 0
        and guard > prev_move
        and shutdown > guard
        and publish > guard
        and handover > publish
        and mark > handover
        and prev_close > mark
        and prev_ended > prev_close
    )


def check_client_session_desktop_guards(session_src: str) -> bool:
    stop_fn = compact(extract_function(session_src, "void ClientSession::StopDesktop()"))
    start_fn = compact(extract_function(session_src, "void ClientSession::StartDesktop("))
    return (
        "input::ReleaseAll();" in stop_fn
        and "std::lock_guardinputLock(m_inputMutex);input::ReleaseAll();" in stop_fn
        and "ProbeEncoderCaps(dev.Get(),info.vendorId)" in start_fn
        and "capsForAdapter(mon->adapterLuid)" in start_fn
        and "ResolveCodecForCaps(cfg.codec,cfg.tenBit,monCaps,caps.hevc,caps.av1)" in start_fn
    )


def check_client_session_vr_decode_hold_reset(session_src: str) -> bool:
    start_fn = compact(extract_function(session_src, "void ClientSession::StartVr()"))
    stop_fn = compact(extract_function(session_src, "void ClientSession::StopVr()"))
    return (
        "m_decodeBoundSinceNs=0;" in start_fn
        and "m_decodeProfileHoldUntilNs=0;" in start_fn
        and "m_decodeBoundSinceNs=0;" in stop_fn
        and "m_decodeProfileHoldUntilNs=0;" in stop_fn
    )


def check_tracking_sample_order(session_src: str) -> bool:
    fn = compact(extract_function(session_src, "void ClientSession::OnPacket("))
    gate = "if(t.sampleTimeNs!=0){if(m_lastTrackingSampleNs!=0&&t.sampleTimeNs<=m_lastTrackingSampleNs)return;m_lastTrackingSampleNs=t.sampleTimeNs;}"
    publish = fn.find("App::Get().Bridge().PublishTracking(")
    return gate in fn and fn.find(gate) < publish


def check_hand_haptic_routing(driver_src: str) -> bool:
    compact_src = compact(driver_src)
    return (
        "vr::VRInputComponentHandle_tHapticHandle()const{returnm_haptic;}" in compact_src
        and "m_hands[i]&&h.componentHandle==m_hands[i]->HapticHandle()" in compact_src
        and compact_src.count("g_shared->bridge.PushHaptic(uint32_t(i)") >= 2
    )


def check_released_controller_clears_local_ray(xr_input_src: str, hmd_app_src: str) -> bool:
    update = compact(extract_function(xr_input_src, "void XrInput::UpdateHandTracking("))
    release = update.find("if(decision.releaseController){clearSuppressedHandInput(i);}")
    hold = update.find("elseif(decision.holdController", release)
    app = compact(extract_function(hmd_app_src, "void App::UpdateTracking("))
    packet_release = app.find("if(handPolicy.releaseController){c={};continue;}")
    return release >= 0 and hold > release and packet_release >= 0


def check_video_sender_guards(sender_src: str) -> bool:
    set_profile = compact(extract_function(sender_src, "void VideoSender::SetProfile("))
    start_at = compact(extract_function(sender_src, "void VideoSender::StartAt("))
    set_max = compact(extract_function(sender_src, "void VideoSender::SetMaxBitrate("))
    send_fn = compact(extract_function(sender_src, "bool VideoSender::Send("))
    on_fb = compact(extract_function(sender_src, "void VideoSender::OnFeedback("))
    send_call_pos = send_fn.find("constsize_tsent=m_packetizer.SendFrame(")
    drop_guard_pos = send_fn.find("if(sent==0){")
    commit_pos = send_fn.find("m_frameIndex=nextIndex;")
    drop_block = send_fn[drop_guard_pos:commit_pos] if drop_guard_pos >= 0 and commit_pos > drop_guard_pos else ""
    setmax_lock_pos = set_max.find("std::lock_guardlock(m_guardMutex);")
    setmax_exchange_pos = set_max.find("m_maxKbps.exchange(kbps,std::memory_order_relaxed);")
    fb_lock_pos = on_fb.find("std::lock_guardguardLock(m_guardMutex);")
    fb_aim_pos = on_fb.find("aim=m_adaptive?m_maxKbps.load(std::memory_order_relaxed):m_targetKbps.load(std::memory_order_relaxed);")
    fb_brake_pos = on_fb.find("brake=rc::LossBrakeStep(m_brake,lossAvg,aim,now);")
    fb_update_pos = on_fb.find("res=m_guard.Update(aim,q,queueFloor,keyframeEpisode,now,lossRate);")
    return (
        "std::lock_guardlock(m_guardMutex);" in set_profile
        and "std::lock_guardlock(m_guardMutex);" in start_at
        and "std::lock_guardlock(m_guardMutex);" in set_max
        and setmax_lock_pos >= 0
        and setmax_exchange_pos > setmax_lock_pos
        and "if(m_adaptive&&kbps>oldMax){" in set_max
        and "m_adaptiveCeilingFound=false;" in set_max
        and "ApplyAdaptiveCeilingRiseConfig(cfg,false);" in set_max
        and "std::lock_guardguardLock(m_guardMutex);" in send_fn
        and "std::lock_guardguardLock(m_guardMutex);" in on_fb
        and fb_lock_pos >= 0
        and fb_aim_pos > fb_lock_pos
        and fb_brake_pos > fb_aim_pos
        and fb_update_pos > fb_brake_pos
        and "constboolguardActive=res.capKbps>0;" in on_fb
        and "constboolbrakeActive=!brake.released&&brake.capKbps>0;" in on_fb
        and "NextAdaptiveCeilingFound(m_adaptiveCeilingFound,res.action,guardActive,brakeActive,brake.released)" in on_fb
        and "ApplyAdaptiveCeilingRiseConfig(cfg,m_adaptiveCeilingFound);" in on_fb
        and "PaceWireRateKbps(paceBase,CurrentFecPercent(),measuredOverhead)" in send_fn
        and "if(m_baseFecPercent>=0&&(measured||total>0||fb.framesLost>0))" in on_fb
        and "FeedbackDtSec(m_lastQueueStepNs,now)" in on_fb
        and "UpdateQueueEmaMs(prev,double(fb.queueDelayMs),queueDtSec)" in on_fb
        and "StepQueueBaselineMs(m_queueBaselineMs,q,baselineDtSec)" in on_fb
        and "UpdateLossAvg(prevLoss,total,fb.fragmentsLost,fb.framesLost,lossDtSec)" in on_fb
        and "AdvanceLossClock(m_lossClock,total>0||fb.framesLost>0,now)" in on_fb
        and send_call_pos >= 0
        and drop_guard_pos > send_call_pos
        and commit_pos > drop_guard_pos
        and "m_keyframeRequested=true;" in drop_block
        and "m_lastSendFailure.store(SendFailureKind::Stopping,std::memory_order_relaxed);" in send_fn[:send_call_pos]
        and "socketRefused?SendFailureKind::SocketRefused:SendFailureKind::OversizeOrInvalid" in drop_block
        and "m_lastSendFailure.store(SendFailureKind::Stopping,std::memory_order_relaxed);" in drop_block
        and "m_lastSendFailure.store(SendFailureKind::None,std::memory_order_relaxed);" in send_fn[commit_pos:]
        and "returnfalse;" in drop_block
        and "if(m_packetizer.LastSendWasPartial())++m_frameIndex;" in drop_block
    )


def check_vr_stream_run_guards(vr_src: str) -> bool:
    run_fn = compact(extract_function(vr_src, "void VrStream::Run()"))
    enc_fn = compact(extract_function(vr_src, "void VrStream::RunEncoder()"))
    sender_fn = compact(extract_function(vr_src, "void VrStream::RunSender()"))
    squeeze_pos = run_fn.find("foveator.Squeeze(ctx.Get(),tex,foveaStart)&&converter->Convert(ctx.Get(),foveator.Output()):converter->Convert(ctx.Get(),tex)")
    motion_pos = run_fn.find("motion.Process(ctx.Get(),view.Get(),turn,fs.fovTan)")
    flush_before_motion = (
        squeeze_pos >= 0
        and motion_pos > squeeze_pos
        and "ctx->Flush();" in run_fn[squeeze_pos:motion_pos]
    )
    release_sync_pos = run_fn.find("if(mutex)mutex->ReleaseSync(0);", motion_pos if motion_pos >= 0 else 0)
    flush_before_release = (
        motion_pos >= 0
        and release_sync_pos > motion_pos
        and "ctx->Flush();" in run_fn[motion_pos:release_sync_pos]
    )
    config_gen_ok = (
        "uint32_tlastConfigGen=shared->configGeneration;" in run_fn
        and "if(currentConfigGen!=lastConfigGen){lastConfigGen=currentConfigGen;motionViews.clear();}" in run_fn
    )
    # The if that guards the motion-estimation block must exclude pressure-skipped frames.
    # Matched on the guard itself, not on a whole condition string: the guard has since gained
    # !skipMotionForIdle and !skipMotionForStride, and a literal copied from the earlier form made
    # this check fail - and its two mutations go stale - with the behaviour unchanged.
    guard_pos = run_fn.rfind("if(converted&&motionReady", 0, motion_pos if motion_pos >= 0 else 0)
    guard_end = run_fn.find("{", guard_pos) if guard_pos >= 0 else -1
    guard_cond = run_fn[guard_pos:guard_end] if guard_pos >= 0 and guard_end > guard_pos else ""
    motion_pressure_ok = (
        "EffectiveMotionPressureFps(" in run_fn
        and "ShouldSkipMotionForGpuPressure(" in run_fn
        and "!skipMotionForPressure" in guard_cond
        and run_fn.count("motion.ResetPrevious();") >= 2
    )
    sender_drop_ok = (
        "if(!m_sender.Send(send.frame,send.meta.data(),uint16_t(send.meta.size()),send.flags,send.encodeMs,send.recovery)){"
        "constSendFailureKindfail=m_sender.LastSendFailure();"
        "if(fail==SendFailureKind::Stopping)break;"
        "m_staleFlush.chainBroken=true;"
        "if(fail==SendFailureKind::SocketRefused){"
        "constint64_tfailNow=rc::NowNs();"
        "if(rc::ShouldProbeSocketRefusedKeyframe(send.frame.keyframe||send.recovery,failNow,socketRefusedProbeUntilNs)){"
        "m_sender.RequestKeyframe();}"
        "m_staleFlush.keyframeSuppressUntilNs=failNow+rc::kSocketRefusedBackoffNs;"
        "}elseif(fail==SendFailureKind::OversizeOrInvalid){"
        "m_sender.RequestKeyframe();if(send.frame.keyframe)m_sender.NotifyOversizeKeyframe();}"
        "continue;}"
        in sender_fn
    )
    return (
        "if(!device||!shared){" in run_fn
        and "if(!device||!shared){" in enc_fn
        and flush_before_motion
        and flush_before_release
        and config_gen_ok
        and motion_pressure_ok
        and sender_drop_ok
    )


def check_vr_stream_diag_ages(vr_src: str) -> bool:
    flow = compact(extract_function(vr_src, "void VrStream::LogFrameFlow("))
    stamps = flow.find("m_jobSinceNs.load(std::memory_order_relaxed);")
    clock = flow.find("constint64_tageNow=rc::NowNs();")
    return (
        stamps >= 0
        and clock > stamps
        and "constdoublejobAgeMs=jobSince?double(ageNow-jobSince)/1e6:-1.0;" in flow
        and "constdoublesendAgeMs=sendSince?double(ageNow-sendSince)/1e6:-1.0;" in flow
    )


def check_vr_stream_boundary_debt_and_flush_order(vr_src: str) -> bool:
    flow = compact(extract_function(vr_src, "void VrStream::LogFrameFlow("))
    sender_fn = compact(extract_function(vr_src, "void VrStream::RunSender()"))
    capture_pos = sender_fn.find("constdoublebacklogBeforeWipeMs=double(m_sender.SendBacklogNs())/1e6;")
    wipe_pos = sender_fn.find("if(gate.resetDebt)m_sender.ResetPacingDebt(rc::FlushSendDebtNs(0,nowNs));")
    log_pos = sender_fn.find("backlogBeforeWipeMs,m_sender.BudgetOverruns(),")
    return (
        capture_pos >= 0
        and wipe_pos > capture_pos
        and log_pos > wipe_pos
        and "constdoubleboundaryDebtMs=double(m_sender.BoundaryDebtNs())/1e6;" in flow
        and "motionPending%u,boundaryDebt%.1fms,encP99%.1fms,sendWaitP99%.1fms,lockP99=%.1fms,convP99=%.1fms,debtP99=%.1fms" in flow
        and "stageLatency.captureLockP99=lockP99;" in flow
        and "stageLatency.convertP99=convertP99;" in flow
        and "stageLatency.boundaryDebtP99=debtP99;" in flow
        and "m_sender.SetStageLatency(stageLatency);" in flow
    )


def check_vr_stream_live_fps_1s(vr_src: str) -> bool:
    flow = compact(extract_function(vr_src, "void VrStream::LogFrameFlow("))
    run_fn = compact(extract_function(vr_src, "void VrStream::Run()"))
    ten_s_pos = flow.find("10'000'000'000LL")
    one_s_block = flow[:ten_s_pos] if ten_s_pos >= 0 else ""
    ten_s_block = flow[ten_s_pos:] if ten_s_pos >= 0 else ""
    store_pos = one_s_block.find("m_lastGameFps.store(double(given1s)/diagSecs,std::memory_order_relaxed);")
    stats_pos = one_s_block.find("constVideoSenderStatss=Stats();")
    return (
        ten_s_pos >= 0
        and store_pos >= 0
        and stats_pos > store_pos
        and "if(diagSecs>0.0&&diagSecs<=2.5){" in one_s_block
        and "m_lastEncFps.store(double(encoded1s)/diagSecs,std::memory_order_relaxed);" in one_s_block
        and "m_lastDroppedFps.store(double(dropped1s)/diagSecs,std::memory_order_relaxed);" in one_s_block
        and "m_lastGameFps.store(" not in ten_s_block
        and "if(streaming&&!m_paused){LogFrameFlow(now);}else{m_diagSinceNs=0;" in run_fn
    )


def check_desktop_stream_guards(desktop_src: str) -> bool:
    ctor = compact(extract_function(desktop_src, "DesktopStream::DesktopStream("))
    run_fn = compact(extract_function(desktop_src, "void DesktopStream::Run()"))
    wants_pos = run_fn.find("boolwanted=m_sender.WantsFrame();")
    pace_pos = run_fn.find("if(!wanted&&t-lastSent<interval)continue;")
    err_branch = compact(extract_function(
        extract_function(desktop_src, "void DesktopStream::Run()"),
        "if (result == DesktopCapture::Result::Lost || result == DesktopCapture::Result::Error)",
    ))
    send_fail_ok = (
        "if(!m_sender.Send(out,&meta,sizeof(meta),0,rc::NsToMs(encEnd-encStart),recovery)){"
        "constSendFailureKindfail=m_sender.LastSendFailure();"
        "if(fail==SendFailureKind::Stopping)break;"
        "chainBroken=true;"
        "if(fail==SendFailureKind::SocketRefused){"
        "constint64_tfailNow=rc::NowNs();"
        "if(rc::ShouldProbeSocketRefusedKeyframe(out.keyframe||recovery,failNow,socketRefusedProbeUntilNs)){"
        "m_sender.RequestKeyframe();}"
        "keyframeSuppressUntilNs=failNow+rc::kSocketRefusedBackoffNs;"
        "}elseif(fail==SendFailureKind::OversizeOrInvalid&&out.keyframe){"
        "encoder->OnOversizeKeyframe();}"
        "lastSent=t;rc::SleepMs(10);}"
        in run_fn
    )
    chain_gate_ok = (
        "if(chainBroken&&!wanted){"
        "if(keyframeSuppressUntilNs>0&&t<keyframeSuppressUntilNs)continue;"
        "m_sender.RequestKeyframe();wanted=true;}"
        in run_fn
    )
    # Official split moved the shared ctor into desktop_stream_common.cpp and the Windows
    # even-dimension rounding to the start of Run(); accept either placement, but keep the
    # invariant that both width and height are aligned before use.
    align_body = ctor + run_fn
    return (
        "m_config.width=AlignEvenDimension(m_config.width);" in align_body
        and "m_config.height=AlignEvenDimension(m_config.height);" in align_body
        and wants_pos >= 0
        and pace_pos > wants_pos
        and "if(!device||FAILED(device->GetDeviceRemovedReason()))" in err_branch
        and chain_gate_ok
        and send_fail_ok
    )


def check_nvenc_guards(nvenc_src: str) -> bool:
    init_fn = compact(extract_function(nvenc_src, "bool Init(ID3D11Device* device, const EncoderConfig& config)"))
    encode_fn = compact(extract_function(nvenc_src, "bool Encode(ID3D11Texture2D* input, bool forceKeyframe, EncodedFrame& out)"))
    dyn_fn = compact(extract_function(nvenc_src, "void SetDynamicFoveation("))
    code = compact(nvenc_src)
    slices_pos = init_fn.find("constbooluseSlices=m_config.sliceCount>1&&!m_config.desktop&&m_config.bitrateKbps>=40000&&!split;")
    inval_pos = init_fn.find("m_canInvalidate=NvencCanUseRefInvalidation(m_config.codec,useSlices,")
    idr_only_ok = (
        "out.keyframe=(m_config.codec==rc::VideoCodec::AV1)?isIntra:(lock.pictureType==NV_ENC_PIC_TYPE_IDR);" in encode_fn
        and "if(isIntra)m_lastIntraTs=ts;" in encode_fn
    )
    qp_boost_ok = (
        "voidOnOversizeKeyframe()override{" in code
        and "if(out.data.size()>2'600'000u)" in encode_fn
        and "out.data.size()<=2'400'000u" in encode_fn
        and "ApplyIdrQpBoost(" in code
    )
    qp_store_pos = encode_fn.find("m_cachedAvgQp.store(m_qpStats.Mean(),std::memory_order_relaxed);")
    qp_reset_pos = encode_fn.find("m_qpStats.Reset();")
    qp_preserve_ok = (
        "if(constfloatcurQpMean=m_qpStats.Mean();curQpMean>=0.0f)m_cachedAvgQp.store(curQpMean,std::memory_order_relaxed);" in encode_fn
        and qp_store_pos >= 0
        and qp_reset_pos > qp_store_pos
        and "m_cachedAvgQp.store(" not in encode_fn[qp_reset_pos:]
    )
    return (
        slices_pos >= 0
        and inval_pos > slices_pos
        and "if(centerDelta==0&&edgeDelta==0){m_qpMap.clear();return;}" in dyn_fn
        and idr_only_ok
        and qp_boost_ok
        and qp_preserve_ok
    )


def check_driver_flush_order(driver_src: str) -> bool:
    # R32 gate hardening (D-track FrameLockGuard refactor): Present used to release both keyed
    # mutexes inline right after Flush() via hand-written dstMutex/syncMutex locals; those
    # locals are gone and the old needle died with them (REVIEW P1-3 shape). Same-strength
    # structural anchors, immune to the guard local's name:
    #   (a) m_ctx->Flush() is *immediately* followed by an explicit <guard>.ReleaseLocks();
    #       call — adjacency is the contract (textures handed back before the shared-memory
    #       frame-metadata writes), not mere ordering;
    #   (b) FrameLockGuard::ReleaseLocks still releases the dst mutex before the sync mutex
    #       (strict reverse of the sync->dst acquisition order).
    code = compact(driver_src)
    flush = code.find("m_ctx->Flush();")
    if flush < 0:
        return False
    tail = code[flush + len("m_ctx->Flush();"):]
    if not re.match(r"[A-Za-z_]\w*\.ReleaseLocks\(\);", tail):
        return False
    body = compact(extract_function(driver_src, "void ReleaseLocks()"))
    dst_rel = body.find("m_dst->ReleaseSync(0);")
    sync_rel = body.find("m_sync->ReleaseSync(0);")
    return dst_rel >= 0 and sync_rel > dst_rel


def check_driver_steamvr_blackscreen_guards(driver_src: str) -> bool:
    hmd_idx = driver_src.find("class Hmd ")
    prov_idx = driver_src.find("class Provider ")
    if hmd_idx < 0 or prov_idx < 0:
        return False
    hmd_src = driver_src[hmd_idx:prov_idx]
    prov_src = driver_src[prov_idx:]

    activate = compact(extract_function(hmd_src, "vr::EVRInitError Activate("))
    init_gfx = compact(extract_function(hmd_src, "bool InitGraphics()"))
    hmd_standby = compact(extract_function(hmd_src, "void EnterStandby() override"))
    frame_timing = compact(extract_function(hmd_src, "void GetFrameTiming("))
    should_block = compact(extract_function(prov_src, "bool ShouldBlockStandbyMode() override"))
    prov_enter = compact(extract_function(prov_src, "void EnterStandby() override"))
    prov_leave = compact(extract_function(prov_src, "void LeaveStandby() override"))

    init_pos = activate.find("InitGraphics();")
    luid_prop_pos = activate.find("Prop_GraphicsAdapterLuid_Uint64")
    return (
        "returnfalse;" not in should_block
        and "headsetConnected" in should_block
        and "StreamerAlive()" in should_block
        and "Log(" in hmd_standby
        and "Log(" in prov_enter
        and "Log(" in prov_leave
        and init_pos >= 0
        and luid_prop_pos > init_pos
        and "m_actualLuid" in activate[init_pos:luid_prop_pos]
        and "dxgi->GetAdapter(" in init_gfx
        and "m_actualLuid=" in init_gfx
        and "if(!timing)return;" in frame_timing
        and "timing->m_nNumFramePresents=1;" in frame_timing
        and "timing->m_nNumMisPresented=0;" in frame_timing
        and "timing->m_nNumDroppedFrames=0;" in frame_timing
        and "timing->m_nReprojectionFlags=0;" in frame_timing
        and "td.SampleDesc.Count=1;" in compact(extract_function(hmd_src, "void CreateSwapTextureSet("))
        and "Prop_GraphicsAdapterLuid_Uint64" in compact(extract_function(hmd_src, "bool RecoverGraphics()"))
        and "if(!GraphicsHealthy()){std::lock_guardlock(m_layerMutex);m_layers.clear();return;}"
        in compact(extract_function(hmd_src, "void Present("))
    )


def check_client_session_vr_state_resync(session_src: str) -> bool:
    start_vr = compact(extract_function(session_src, "void ClientSession::StartVr()"))
    launch_vr = compact(extract_function(session_src, "void ClientSession::LaunchSteamVr()"))
    handle_msg = compact(extract_function(session_src, "void ClientSession::HandleMessage(const json& m)"))
    notify_vr = compact(extract_function(session_src, "void ClientSession::NotifyVrState("))
    close_fn = compact(extract_function(session_src, "void ClientSession::Close(const std::string& reason)"))
    unpause_pos = start_vr.find("vr->SetPaused(false);")
    unpause_close_rollback = (
        'if(m_closed.load(std::memory_order_acquire)){'
        'if(!m_replaced.load(std::memory_order_relaxed))App::Get().Bridge().SetHeadsetConnected(false);'
        'return;}'
    )
    unpause_rollback_pos = start_vr.find(unpause_close_rollback, unpause_pos) if unpause_pos >= 0 else -1
    unpause_running_pos = start_vr.find("if(vr->Running()){", unpause_pos) if unpause_pos >= 0 else -1
    unpause_ret = start_vr.find("return;", unpause_running_pos) if unpause_running_pos >= 0 else -1
    unpause_branch = start_vr[unpause_pos:unpause_ret] if unpause_pos >= 0 and unpause_ret > unpause_pos else ""
    running_pos = launch_vr.find("if(stream->Running()){")
    running_ret = launch_vr.find("return;", running_pos) if running_pos >= 0 else -1
    running_branch = launch_vr[running_pos:running_ret] if running_pos >= 0 and running_ret > running_pos else ""
    cfg_pos = start_vr.find("bridge.Configure(")
    conn_pos = start_vr.find("bridge.SetHeadsetConnected(true);", cfg_pos if cfg_pos >= 0 else 0)
    post_close = "if(m_closed.load(std::memory_order_acquire)){if(!m_replaced.load(std::memory_order_relaxed))bridge.SetHeadsetConnected(false);return;}"
    post_close_pos = start_vr.find(post_close, conn_pos if conn_pos >= 0 else 0)
    tick_pos = handle_msg.find('if(type=="_tick"){')
    tick_end = handle_msg.find('if(type==', tick_pos + 1) if tick_pos >= 0 else -1
    tick_branch = handle_msg[tick_pos:tick_end] if tick_pos >= 0 and tick_end > tick_pos else ""
    tick_running_pos = tick_branch.find("if(m_vr&&m_vr->Running()){")
    tick_timeout_pos = tick_branch.find("90'000'000'000LL")
    restart_pos = handle_msg.find('if(type=="vr.restartSteamVR"){')
    restart_end = handle_msg.find('if(type==', restart_pos + 1) if restart_pos >= 0 else -1
    restart_branch = handle_msg[restart_pos:restart_end] if restart_pos >= 0 and restart_end > restart_pos else ""
    notify_call = 'App::Get().OnVrStateChanged("running",curProducer,curApp);'
    return (
        "vr->RequestKeyframe();" in unpause_branch
        and "if(vr->Running()){" in unpause_branch
        and 'm_vrState="running";' in unpause_branch
        and "m_steamVrLaunchNs=0;" in unpause_branch
        and 'SendControl({{"type",rc::msg::kVrState},{"state","running"}' in unpause_branch
        and notify_call in unpause_branch
        and cfg_pos >= 0
        and "if(!bridge.Configure(dc,cfg.tenBit,needsRestart)){" in start_vr
        and 'NotifyVrState("error","steamvr","","SteamVRdisplaysetupfailed.","notice.vrError");' in start_vr
        and conn_pos > cfg_pos
        and post_close_pos > conn_pos
        and "stream->RequestKeyframe();" in running_branch
        and 'm_vrState="running";' in running_branch
        and "m_steamVrLaunchNs=0;" in running_branch
        and 'SendControl({{"type",rc::msg::kVrState},{"state","running"}' in running_branch
        and notify_call in running_branch
        and "if(m_vr&&m_vr->Running())arm=false;" in launch_vr
        and "if(m_vr&&m_vr->Running())arm=false;" in handle_msg
        and tick_pos >= 0
        and tick_running_pos >= 0
        and tick_timeout_pos > tick_running_pos
        and "m_steamVrLaunchNs=0;" in tick_branch
        and 'm_vrState="running";' in tick_branch
        and 'SendControl({{"type",rc::msg::kVrState},{"state","running"}' in tick_branch
        and notify_call in tick_branch
        and unpause_rollback_pos > unpause_pos
        and unpause_running_pos > unpause_rollback_pos
        and restart_branch.find("StopVr();") >= 0
        and restart_branch.find("RetirePool::Global().WaitIdle(") > restart_branch.find("StopVr();")
        and restart_branch.find("steamvr::Restart();") > restart_branch.find("RetirePool::Global().WaitIdle(")
        and "if(m_closed.load(std::memory_order_acquire))return;" in restart_branch
        and restart_branch.find("StartVr();") > restart_branch.find("steamvr::Restart();")
        and "if(!VrOf())return;" in restart_branch
        and 'NotifyVrState("launching","steamvr","");' in restart_branch
        and "StartVr();" in launch_vr
        and "if(m_closed.load(std::memory_order_acquire)||!VrOf())return;" in launch_vr
        and 'if(state=="launching"&&(m_steamVrLaunchNs==0||(m_vr&&m_vr->Running()))){' in notify_vr
        and "if(!m_replaced.load(std::memory_order_relaxed)){App::Get().Bridge().SetHeadsetConnected(false);" in close_fn
    )


def check_bridge_liveness_writers(bridge_host_src: str) -> bool:
    start_fn = compact(extract_function(bridge_host_src, "bool VrBridgeHost::Start("))
    stop_fn = compact(extract_function(bridge_host_src, "void VrBridgeHost::Stop()"))
    heartbeat_fn = compact(extract_function(bridge_host_src, "void VrBridgeHost::HeartbeatLoop("))
    reset_fn = compact(extract_function(bridge_host_src, "void VrBridgeHost::ResetPlayspaceOffset("))
    add_fn = compact(extract_function(bridge_host_src, "void VrBridgeHost::AddPlayspaceDelta("))
    set_fn = compact(extract_function(bridge_host_src, "void VrBridgeHost::SetPlayspaceOffset("))
    return (
        "InterlockedExchange64(&m_shared->streamerHeartbeatNs,now);" in heartbeat_fn
        and "InterlockedExchange64(&shared->streamerHeartbeatNs,rcvr::QpcNowNs());" in start_fn
        # Space Drag: every playspace writer must stay wired to the shared-memory
        # publish. Dropping any of these leaves the driver reading a stale offset.
        and "WritePlayspace(shared,m_playspace)" in start_fn
        and "WritePlayspace(m_shared,m_playspace)" in stop_fn
        and "WritePlayspace(m_shared,psCopy)" in heartbeat_fn
        and "WritePlayspace(m_shared,m_playspace)" in reset_fn
        and "WritePlayspace(m_shared,m_playspace)" in add_fn
        and "WritePlayspace(m_shared,m_playspace)" in set_fn
    )


def check_driver_hand_render_model(driver_src: str) -> bool:
    activate_fn = extract_function(driver_src, "HandDevice::Activate(")
    if not activate_fn:
        cls_idx = driver_src.find("class HandDevice")
        if cls_idx < 0:
            cls_idx = driver_src.find("struct HandDevice")
        if cls_idx >= 0:
            activate_fn = extract_function(driver_src[cls_idx:], "Activate(")
    c = compact(activate_fn)
    m = re.search(r'Prop_RenderModelName_String,"\{rincast\}([^"]+)"', c)
    if not m or m.group(1) != "rincast_hand":
        return False
    model_name = m.group(1)
    return any((REPO / "pc/driver-openvr").rglob(f"{model_name}.obj"))


def check_video_transport_burst_spread(transport_src: str) -> bool:
    send_fn = compact(extract_function(transport_src, "size_t VideoPacketizer::SendFrame("))
    parity_pos = send_fn.find("if(send(PacketType::VideoParity,")
    parity_group_pos = send_fn.find("VideoParityHeaderph{};")
    return (
        "4'500'000LL" in send_fn
        and parity_group_pos >= 0
        and parity_pos > parity_group_pos
        and         "burstSpreadNs>0&&sent>0&&(sent%24)==0" in send_fn[parity_group_pos:parity_pos]
        and send_fn.count("return0;") >= 4
        and "if(!send(PacketType::Video,&h,sizeof(h),m_frame.data()+offset,len)){" in send_fn
        and "m_lastPartialSend=sent>0;" in send_fn
    )


def check_video_transport_boundary_debt(transport_src: str) -> bool:
    send_fn = compact(extract_function(transport_src, "size_t VideoPacketizer::SendFrame("))
    mode_switch_pos = send_fn.find("if(m_wasBurstMode&&!(budgetNs>0&&paced)){")
    mode_reset_pos = send_fn.find("m_lastBoundaryDebtNs.store(0,std::memory_order_relaxed);",
                                  mode_switch_pos if mode_switch_pos >= 0 else 0)
    measure_pos = send_fn.find("m_lastBoundaryDebtNs.store(m_nextSendNs>boundaryNow?m_nextSendNs-boundaryNow:0,std::memory_order_relaxed);")
    wait_pos = send_fn.find("if(m_nextSendNs>NowNs()&&!WaitDue(m_nextSendNs,false)){")
    return (
        mode_switch_pos >= 0
        and mode_reset_pos > mode_switch_pos
        and measure_pos > mode_reset_pos
        and wait_pos > measure_pos
    )


def check_video_sender_boundary_debt_log(sender_src: str) -> bool:
    send_fn = compact(extract_function(sender_src, "bool VideoSender::Send("))
    return (
        "constdoubleboundaryDebtMs=double(m_packetizer.LastBoundaryDebtNs())/1e6;" in send_fn
        and send_fn.count(",overruns%u,boundaryDebt%.1fms\"") == 2
    )


def check_video_sender_loss_brake_log(sender_src: str) -> bool:
    fb_fn = compact(extract_function(sender_src, "void VideoSender::OnFeedback("))
    return (
        "constuint32_tprevBrakeCap=m_brake.capKbps;" in fb_fn
        and 'elseif(prevBrakeCap!=0&&brake.capKbps>prevBrakeCap){RC_LOGD("Stream%u:lossbrakeclimbedto%ukbps(loss%.1f%%)"' in fb_fn
        and "std::max<int64_t>(0,(m_brake.holdUntilNs-now+500'000'000LL)/1'000'000'000LL);" in fb_fn
    )


def check_remote_desktop_capture_cancel_guard(remote_capture_src: str) -> bool:
    init_fn = compact(extract_function(remote_capture_src, "bool RemoteDesktopCapture::Init("))
    cancel_fn = compact(extract_function(remote_capture_src, "void RemoteDesktopCapture::CancelIo("))
    cap_fn = compact(extract_function(remote_capture_src, "DesktopCapture::Result RemoteDesktopCapture::Capture("))
    warn_pos = cap_fn.find('RC_LOGW("RemoteDesktopCapture:videopipedisconnectedfor%s;reconnecting"')
    guard_pos = cap_fn.find("if(m_cancelled.load(std::memory_order_acquire)){Disconnect();returnDesktopCapture::Result::Lost;}")
    return (
        "m_cancelled.store(false,std::memory_order_release);" in init_fn
        and "m_cancelled.store(true,std::memory_order_release);" in cancel_fn
        and "if(m_cancelled.load(std::memory_order_acquire))returnDesktopCapture::Result::Lost;" in cap_fn
        and guard_pos >= 0
        and warn_pos > guard_pos
    )


def check_desktop_stream_quiet_nonblocking(desktop_src: str, remote_capture_src: str, remote_h_src: str) -> bool:
    # D-1: Quiet() stays "flags + wake-ups only". The cancel issued under m_captureMutex must be the
    # non-blocking variant; the capture's 3 s bounded wait stays only on the Shutdown/join paths that
    # default waitForExit=true.
    quiet_fn = compact(extract_function(desktop_src, "void DesktopStream::Quiet()"))
    remote_cancel = compact(extract_function(remote_capture_src, "void RemoteDesktopCapture::CancelIo("))
    adapter_cancel = compact(extract_function(remote_capture_src, "void DesktopCaptureSource::CancelIo("))
    header = compact(remote_h_src)
    early_return = remote_cancel.find("if(!waitForExit)return;")
    return (
        "m_activeCapture->CancelIo(false);" in quiet_fn
        and early_return >= 0
        and "CancelSynchronousIo(dup);if(!waitForExit)return;" in remote_cancel
        and "remote->CancelIo(waitForExit);" in adapter_cancel
        and header.count("voidCancelIo(boolwaitForExit=true);") == 2
    )


def check_remote_desktop_capture_r33_rework(remote_capture_src: str, remote_h_src: str, desktop_src: str) -> bool:
    # R33 T2.2: (A) Init must not wipe the parent's latched cancel; (B) the connect/handshake path
    # is bounded; (C) the desktop ring keyed-mutex acquire shares the device-gate budget; (D)
    # Shutdown() joins with the default waitForExit=true cancel, not the non-blocking variant.
    header = compact(remote_h_src)
    whole = compact(remote_capture_src)
    init_fn = compact(extract_function(remote_capture_src, "bool RemoteDesktopCapture::Init("))
    shutdown_fn = compact(extract_function(remote_capture_src, "void RemoteDesktopCapture::Shutdown()"))
    connect_fn = compact(extract_function(remote_capture_src, "bool RemoteDesktopCapture::ConnectAndInit()"))
    cap_fn = compact(extract_function(remote_capture_src, "DesktopCapture::Result RemoteDesktopCapture::Capture("))
    helper_fn = compact(extract_function(remote_capture_src, "AcquireDesktopKeyedWithGate(std::timed_mutex*"))
    cancel_req_fn = compact(extract_function(remote_capture_src, "bool RemoteDesktopCapture::CancelRequested() const"))
    source_init = compact(extract_function(remote_capture_src, "bool DesktopCaptureSource::Init("))
    desktop_run = compact(extract_function(desktop_src, "void DesktopStream::Run()"))

    # A: parent cancel flag survives Init; CancelRequested() ORs the local flag with the stop flag.
    a_stopflag_declared = (
        "conststd::atomic<bool>*stopFlag=nullptr" in header
        and "conststd::atomic<bool>*m_stopFlag=nullptr;" in header
        and "boolCancelRequested()const;" in header
    )
    a_entry_recheck = (
        "if(stopFlag&&stopFlag->load(std::memory_order_acquire))returnfalse;" in init_fn
        and init_fn.find("if(stopFlag") < init_fn.find("m_cancelled.store(false,")
    )
    a_cancel_req = (
        "boolRemoteDesktopCapture::CancelRequested()const" in cancel_req_fn
        and "m_cancelled.load(std::memory_order_acquire)" in cancel_req_fn
        and "returnm_stopFlag!=nullptr&&m_stopFlag->load(std::memory_order_acquire);" in cancel_req_fn
    )
    a_call_site = "remote->Init(device,monitor,outWidth,outHeight,&m_cancelled)" in source_init
    a_connect_rechecks = connect_fn.count("CancelRequested()") >= 4
    a_ok = a_stopflag_declared and a_entry_recheck and a_cancel_req and a_call_site and a_connect_rechecks

    # B: bounded busy-instance wait + pipe timeouts; the duplicate thread handle no longer asks for
    # THREAD_TERMINATE (never issued).
    b_ok = (
        "WaitNamedPipeW(" in connect_fn
        and "WaitNamedPipeW(videoPipe.c_str(),2000)" in connect_fn
        and "COMMTIMEOUTSpipeTimeouts{};" in connect_fn
        and "SetCommTimeouts(h,&pipeTimeouts);" in connect_fn
        and "THREAD_TERMINATE" not in whole
        and "THREAD_SET_CONTEXT|THREAD_QUERY_LIMITED_INFORMATION|SYNCHRONIZE" in whole
    )

    # C: gate-shared keyed acquire (key 1, abandoned released back exactly once). The helper owns the
    # abandoned ReleaseSync(0); the caller releases only on the acquired path, so the mutex is never
    # double-released.
    c_ok = (
        "AcquireDesktopKeyedWithGate" in whole
        and "AcquireSync(1,leftMs)" in whole
        and helper_fn.count("ReleaseSync(0)") == 1
        and cap_fn.count("ReleaseSync(0)") == 1
        and whole.count("ReleaseSync(0)") == 2
        and "std::timed_mutex*m_deviceGate=nullptr;" in header
        and "voidSetDeviceGate(std::timed_mutex*gate);" in header
        and "AcquireDesktopKeyedWithGate(m_deviceGate,m_ringMutex[reply.slot].Get(),kDesktopDeviceGateBudgetMs,&hr)" in cap_fn
        and "std::timed_mutexdeviceGate;" in desktop_run
        and "capture.SetDeviceGate(&deviceGate);" in desktop_run
        and "std::unique_lock<std::timed_mutex>d3dGate(deviceGate,std::defer_lock);" in desktop_run
        and "d3dGate.try_lock()" in desktop_run
        and "d3dGate.try_lock_for(std::chrono::milliseconds(kDesktopDeviceGateBudgetMs))" in desktop_run
    )

    # D: Shutdown() issues the waitForExit=true cancel (bare CancelIo()), never CancelIo(false).
    d_ok = "CancelIo();" in shutdown_fn and "CancelIo(false)" not in shutdown_fn

    return a_ok and b_ok and c_ok and d_ok


def check_amf_probe_guards(amf_src: str) -> bool:
    probe_fn = compact(extract_function(amf_src, "bool AmfProbe("))
    return (
        "compCaps->GetAccelerationType()!=amf::AMF_ACCEL_NOT_SUPPORTED;" in probe_fn
        and "c->Terminate();" in probe_fn
        and "ctx->Terminate();" in probe_fn
    )


def check_mf_encoder_guards(mf_src: str) -> bool:
    init_fn = compact(extract_function(mf_src, "bool Init(ID3D11Device* device, const EncoderConfig& config)"))
    in_type_idx = init_fn.find("automakeInType=")
    in_type_block = init_fn[in_type_idx:] if in_type_idx >= 0 else ""
    code = compact(mf_src)
    return (
        "t->SetUINT32(MF_MT_VIDEO_PRIMARIES,MFVideoPrimaries_BT709);" in in_type_block
        and "t->SetUINT32(MF_MT_TRANSFER_FUNCTION,MFVideoTransFunc_709);" in in_type_block
        and "t->SetUINT32(MF_MT_YUV_MATRIX,MFVideoTransferMatrix_BT709);" in in_type_block
        and "t->SetUINT32(MF_MT_VIDEO_NOMINAL_RANGE,MFNominalRange_16_235);" in in_type_block
        and "ComPtr<IMFMediaType>inType=makeInType(true);" in in_type_block
        and "if(nowNs-startNs<kFastYieldNs)SwitchToThread();" in code
    )


def check_color_converter_cache_release(convert_src: str) -> bool:
    dtor = compact(extract_function(convert_src, "ColorConverter::~ColorConverter()"))
    init_fn = compact(extract_function(convert_src, "bool ColorConverter::Init("))
    reset = init_fn.find("ResetInputCache();")
    drop = init_fn.find("DropSrvCache(m_yuv.Get(),kColorConvertSrvCacheGuid);")
    yuv = init_fn.find("m_yuv.Reset();")
    assign = compact(extract_function(convert_src, "ColorConverter& ColorConverter::operator=("))
    convert_fn = compact(extract_function(convert_src, "bool ColorConverter::Convert("))
    lost = convert_fn.find("GetDeviceRemovedReason()")
    lost_reset = convert_fn.find("ResetInputCache();", lost if lost >= 0 else 0)
    lost_drop = convert_fn.find("DropSrvCache(m_yuv.Get(),kColorConvertSrvCacheGuid);", lost_reset if lost_reset >= 0 else 0)
    return (
        "ResetInputCache();" in dtor
        and "DropSrvCache(m_yuv.Get(),kColorConvertSrvCacheGuid);" in dtor
        and "ResetInputCache();" in assign
        and "DropSrvCache(m_yuv.Get(),kColorConvertSrvCacheGuid);" in assign
        and 0 <= lost < lost_reset < lost_drop
        and 0 <= reset < drop < yuv
    )


def check_foveator_cache_release(foveator_src: str) -> bool:
    init_fn = compact(extract_function(foveator_src, "bool Foveator::Init("))
    release = compact(extract_function(foveator_src, "void Foveator::ReleaseInputCache()"))
    drop = init_fn.find("ReleaseInputCache();")
    output = init_fn.find("m_output.Reset();")
    return (
        "Foveator::~Foveator()" in compact(foveator_src)
        and "SetPrivateDataInterface(kFoveatorSrvCacheGuid,nullptr);" in release
        and 0 <= drop < output
    )


def check_foveator_hdr_guards(foveator_src: str) -> bool:
    code = compact(foveator_src)
    squeeze_fn = compact(extract_function(foveator_src, "bool Foveator::Squeeze("))
    return (
        "float3ToSdrSrgb(float3c)" in code
        and "if(layout.w>0.5)res.rgb=ToSdrSrgb(res.rgb);" in code
        and "m_inputIsHdrFloat=(sd.Format==DXGI_FORMAT_R16G16B16A16_FLOAT);" in squeeze_fn
    )


def check_desktop_capture_shutdown(capture_src: str) -> bool:
    fn = compact(extract_function(capture_src, "void DesktopCapture::Shutdown()"))
    return (
        "m_cursorColor.Reset();" in fn
        and "m_cursorInvert.Reset();" in fn
        and "m_ctx.Reset();" in fn
        and "m_device.Reset();" in fn
    )


def check_pc_audio_guards(audio_src: str) -> bool:
    code = compact(audio_src)
    match_fn = compact(extract_function(audio_src, "bool EndpointMatchesName("))
    fallback_fn = compact(extract_function(audio_src, "ComPtr<IMMDevice> FindFallbackRenderEndpoint()"))
    wait_pos = code.find("constDWORDwaitRes=WaitForSingleObject(event,200);")
    pad_pos = code.find("if(FAILED(client->GetCurrentPadding(&padding)))break;", wait_pos if wait_pos >= 0 else 0)
    timeout_cont_pos = code.find("if(waitRes!=WAIT_OBJECT_0)continue;", wait_pos if wait_pos >= 0 else 0)
    return (
        "FAILED(hr=client->Start())" in code
        and "if(FAILED(client->Start())){" in code
        and wait_pos >= 0
        and pad_pos > wait_pos
        and timeout_cont_pos > pad_pos
        and "PKEY_DeviceInterface_FriendlyName" in code
        and "NormalizeEndpointToken(ifaceName)" in match_fn
        and "constERoleroles[]={eConsole,eMultimedia};" in fallback_fn
    )


def check_pc_audio_level_meters(audio_src: str) -> bool:
    # The Audio page's meters cost nothing while that page is shut: both audio threads gate
    # their pushing on the one switch, and measure what is actually sent - the loopback
    # after its gain, the microphone after its soft limiter. The loopback's one scan of a
    # frame also feeds the ten-second line, so the meter never scans twice.
    code = compact(audio_src)
    switch = "constboolmetersOn=g_levelMetersEnabled.load(std::memory_order_relaxed);"
    loopback = compact(extract_function(audio_src, "void AudioStreamer::Run()"))
    mic = compact(extract_function(audio_src, "void MicPlayer::Run()"))
    return (
        "if(metersOn)g_speakerPeak.Push(framePeak);" in loopback
        and 0 <= loopback.find("constfloatframePeak=audio::BlockLevel(")
        < loopback.find("if(metersOn)g_speakerPeak.Push(framePeak);")
        and loopback.count(switch) == 1
        and "if(metersOn)meterPeak=std::max(meterPeak,std::fabs(v));" in mic
        and "if(metersOn)g_micPeak.Push(meterPeak);" in mic
        and mic.count(switch) == 1
        and 0 <= mic.find("constfloatv=rc::SoftLimitSample(rawV,0.90f);") < mic.find("if(metersOn)meterPeak=")
        and 0 <= mic.find("render->ReleaseBuffer(frames,0);") < mic.find("if(metersOn)g_micPeak.Push(meterPeak);")
        and "voidSetLevelMetersEnabled(boolenabled){g_levelMetersEnabled.store(enabled,std::memory_order_relaxed);}"
        in code
    )


def check_app_audio_meter(app_src: str) -> bool:
    # The meter's read-out runs only while the Audio page is open during a stream, switches
    # the measuring on and off around itself, and is joined before the UI it pushes to goes.
    wanted = compact(extract_function(app_src, "void App::SetAudioMeterWanted(bool wanted)"))
    update = compact(extract_function(app_src, "void App::UpdateAudioMeter()"))
    loop = compact(extract_function(app_src, "void App::AudioMeterLoop()"))
    shutdown = compact(extract_function(app_src, "void App::Shutdown()"))
    started = compact(extract_function(app_src, "void App::OnSessionStarted("))
    ended = compact(extract_function(app_src, "void App::OnSessionEnded("))
    spinning = loop.find("while(!m_audioMeterStop.load(std::memory_order_relaxed)){")
    pushed = loop.find('PushUi({{"type","audioLevel"},')
    return (
        "m_audioMeterWanted=wanted;" in wanted
        and wanted.endswith("UpdateAudioMeter();}")
        and "constboolrun=m_audioMeterWanted&&m_streaming.load(std::memory_order_relaxed)&&!ShuttingDown();" in update
        # Stopping only signals: a session ending must not wait on the read-out.
        and "if(!run){m_audioMeterStop.store(true,std::memory_order_relaxed);return;}" in update
        and "if(m_audioMeterThread.joinable())m_audioMeterThread.join();" in update
        and "m_audioMeterThread=std::thread([this]{AudioMeterLoop();});" in update
        and 0 <= loop.find("audio::SetLevelMetersEnabled(true);") < spinning < pushed
        and pushed < loop.find("audio::SetLevelMetersEnabled(false);")
        and "speaker.Step(audio::TakeSpeakerPeak(),dtNs)" in loop
        and "mic.Step(audio::TakeMicPeak(),dtNs)" in loop
        and "m_streaming=true;UpdateAudioMeter();" in started
        and "m_streaming=false;UpdateAudioMeter();" in ended
        and '}elseif(type=="setAudioMeter"){SetAudioMeterWanted(' in compact(app_src)
        and 0
        <= shutdown.find("if(m_audioMeterThread.joinable())m_audioMeterThread.join();")
        < shutdown.find("m_uiSink=nullptr;")
        < shutdown.find("m_server.Stop();")
    )


def check_pc_ime_state(ime_src: str) -> bool:
    # The input method of the window in front, as asked on the watcher's thread: a window that
    # may not be asked reads as unknown (never as "letters"), the question never waits long,
    # and the switch keys go out through the ordinary injection, released in reverse.
    code = compact(ime_src)
    query = compact(extract_function(ime_src, "ImeState QueryForegroundIme(ImeReading* reading)"))
    toggle = compact(extract_function(ime_src, "void ToggleForegroundIme()"))
    run = compact(extract_function(ime_src, "void ImeWatcher::Run("))
    stop = compact(extract_function(ime_src, "void ImeWatcher::Stop()"))
    return (
        "if(ImeLangOf(langId).empty())returnfinish(ClassifyIme(langId,false,0));" in query
        and "constHWNDimeWnd=ImmGetDefaultIMEWnd(front);" in query
        and "SendMessageTimeout(imeWnd,WM_IME_CONTROL,kImcGetConversionMode,0,kAskFlags,kAskTimeoutMs,&answer)" in query
        and "constexprWPARAMkImcGetConversionMode=0x0001;" in code
        and "returnfinish(ClassifyIme(langId,asked!=0,int(answer)));" in query
        and "constexprUINTkAskFlags=SMTO_ABORTIFHUNG|SMTO_ERRORONEXIT;" in code
        and 0
        <= toggle.find("conststd::vector<uint16_t>keys=ImeToggleKeys(langId);")
        < toggle.find("for(uint16_tvk:keys)Key(vk,true);")
        < toggle.find("for(autoit=keys.rbegin();it!=keys.rend();++it)Key(*it,false);")
        # Only a state the PC could actually read reaches the headset, and only when it is new.
        and "constboolnews=state.mode!=ImeMode::Unknown&&(!heard||!(state==last));"
        "if(news){heard=true;last=state;if(sink)sink(state);}" in run
        and "if(m_thread.joinable()&&m_thread.get_id()!=std::this_thread::get_id())m_thread.join();" in stop
    )


def check_session_ime_watch(session_src: str) -> bool:
    # The headset hears about the input method only while it may type: the watcher starts with
    # a session that allows input and when input is allowed later, stops when input is
    # withdrawn and before anything else comes down at close, and the headset's request to
    # switch is refused like any other input while input is not allowed.
    start = compact(extract_function(session_src, "void ClientSession::Start()"))
    watch = compact(extract_function(session_src, "void ClientSession::StartImeWatch()"))
    setting = compact(extract_function(session_src, "void ClientSession::ApplyInputSetting("))
    close = compact(extract_function(session_src, "void ClientSession::Close("))
    on_control = compact(extract_function(session_src, "void ClientSession::OnControl("))
    # R32 P1-7/P1-9 reshaped Close: the closed-latch, the worker handover and the watcher stop now
    # share m_lifecycleMutex, so StopImeWatch is deliberately NOT the first statement - it runs
    # right after that block, which is what makes it race-proof against a concurrent
    # ApplyInputSetting(true) restarting the watcher. The invariant the contract guards is the
    # ORDER: latched closed -> StopImeWatch -> the first thing that touches the peer or the streams.
    # (R32 TS-threads report, Close rewrite; a startswith anchor would only pin the old spelling.)
    closed_latch = close.find("firstClose=!m_closed.exchange(true);")
    stop_watch = close.find("StopImeWatch();")
    disconnect = close.find("m_connection->SendDisconnect();")
    quiet_vr = close.find("vr->Quiet();")
    retire_desktop = close.find("RetireDesktopStreams(")
    release_input = close.find("input::ReleaseAll();")
    return (
        "if(m_inputAllowed.load())StartImeWatch();" in start
        # memory_order is spelled out on the closed check now; both forms guard the same race.
        and re.search(r"if\(m_closed\.load\(std::memory_order_\w+\)\|\|m_imeWatcher\.Running\(\)\)return;", watch)
        and 'SendControl({{"type",rc::msg::kImeState},{"mode",state.ModeName()},{"lang",state.lang}});' in watch
        and "if(allowed)StartImeWatch();elseStopImeWatch();" in setting
        and closed_latch >= 0 and stop_watch > closed_latch
        and disconnect >= 0 and stop_watch < disconnect
        and quiet_vr >= 0 and stop_watch < quiet_vr
        and retire_desktop >= 0 and stop_watch < retire_desktop
        and release_input >= 0 and stop_watch < release_input
        # ...and while input is not allowed such a request is dropped with a (throttled) log line.
        # R32 P0-2 reshaped both guards: the refusal condition moved into a named `injects` set and
        # a closed-session drop was added ahead of it. Anchor on the guards themselves (the refusal
        # still consumes kImeToggle through the shared `injects` set, which contains exactly the
        # direct-injection types incl. kPcKeyboard/kImeToggle), not on the old spelling.
        and "constboolinjects=type==rc::msg::kMouseButton||type==rc::msg::kMouseWheel||type==rc::msg::kKey||type==rc::msg::kText||type==rc::msg::kPcKeyboard||type==rc::msg::kImeToggle;" in on_control
        and "if(injects){std::lock_guardinputLock(m_inputMutex);if(m_closed.load(std::memory_order_acquire))return;" in on_control
        and "if(!m_inputAllowed){NoteInputRefused(type);return;" in on_control
        # The closed-session drop must precede the permission note (a closed session says nothing).
        and on_control.find("if(m_closed.load(std::memory_order_acquire))return;")
            < on_control.find("if(!m_inputAllowed){NoteInputRefused(type);return;")
        and "type==rc::msg::kImeToggle){input::ToggleForegroundIme();return;}" in on_control
    )


def check_setup_message_loop(setup_src: str) -> bool:
    run_fn = compact(extract_function(setup_src, "int RunWindow(HINSTANCE inst)"))
    main_fn = compact(extract_function(setup_src, "int WINAPI wWinMain("))
    loop_match = re.search(
        r"while\((?:GetMessageW\(&([A-Za-z_]\w*),nullptr,0,0\)(?:>0)?|"
        r"\([A-Za-z_]\w*=GetMessageW\(&([A-Za-z_]\w*),nullptr,0,0\)\)>0)\)\{([^}]*)\}",
        run_fn,
    )
    if not loop_match:
        return False
    msg_var = loop_match.group(1) or loop_match.group(2)
    loop_body = loop_match.group(3)
    trans_pos = loop_body.find(f"TranslateMessage(&{msg_var});")
    disp_pos = loop_body.find(f"DispatchMessageW(&{msg_var});")
    return (
        "wc.lpfnWndProc=WndProc;" in run_fn
        and "ShowWindow(g.hwnd,SW_SHOWNORMAL);" in run_fn
        and trans_pos >= 0
        and disp_pos > trans_pos
        and "returnRunWindow(inst);" in main_fn
    )


def check_setup_button_and_close_paths(setup_src: str) -> bool:
    wndproc_fn = compact(extract_function(setup_src, "LRESULT CALLBACK WndProc("))
    paint_fn = compact(extract_function(setup_src, "void Paint(HDC dc, const RECT& client)"))
    close_fn = compact(extract_function(setup_src, "void Close()"))
    activate_fn = compact(extract_function(setup_src, "void Activate(int i)"))

    destroy_quit_ok = (
        "caseWM_DESTROY:PostQuitMessage(0);return0;" in wndproc_fn
        and "returnDefWindowProcW(hwnd,msg,wp,lp);" in wndproc_fn
    )
    close_ok = (
        "DestroyWindow(g.hwnd);" in close_fn
        or "EndDialog(" in close_fn
        or "PostQuitMessage(" in close_fn
    )
    custom_ui_ok = (
        close_ok
        and "elseif(it.run)it.run();" in activate_fn
        # R33: the installer moved to localized strings (UiStrings) and addBottomPair/addBottomSingle
        # helpers, so no L"Cancel" literal reaches Paint() any more. What must stay pinned is the
        # WIRING - a secondary button whose action is Close on every page that has one, and the two
        # primary actions routed to StartWork - not one button-label spelling. Both layouts are
        # accepted; the paired mutations below are what stop these alternatives from drifting into
        # no-ops.
        and sum(paint_fn.count(token) for token in (
            'AddButton(L"Cancel",0,left,Close);',       # pre-R33 literal-label layout
            "addBottomPair(ui.btnCancel,Close,",        # R33 Cancel on the Choose/Remove pages
            "addBottomPair(ui.btnClose,Close,",         # R33 Close on the Done page
            "addBottomSingle(ui.btnClose,1,Close);",    # R33 single Close on Failed/Working pages
        )) >= 2
        and ('AddButton(g.updating?L"Update":L"Install",1,right,StartWork);' in paint_fn
             or "addBottomPair(ui.btnCancel,Close,g.updating?ui.btnUpdate:ui.btnInstall,1,StartWork);" in paint_fn)
        and ('AddButton(L"Remove",2,right,StartWork);' in paint_fn
             or "addBottomPair(ui.btnCancel,Close,ui.btnRemove,2,StartWork);" in paint_fn)
        and "caseWM_LBUTTONDOWN:g.pressed=HitTest(" in wndproc_fn
        and "caseWM_LBUTTONUP:" in wndproc_fn
        and "if(at>=0&&at==was)Activate(at);" in wndproc_fn
        and "caseWM_KEYDOWN:" in wndproc_fn
        and "if(wp==VK_RETURN)" in wndproc_fn
        and "returnActivate(i),0;" in wndproc_fn
        and "elseif(wp==VK_ESCAPE&&g.page!=Page::Working){Close();}" in wndproc_fn
    )
    wm_command_pos = wndproc_fn.find("caseWM_COMMAND:")
    wm_command_block = wndproc_fn[wm_command_pos:] if wm_command_pos >= 0 else ""
    wm_command_ui_ok = (
        wm_command_pos >= 0
        and "StartWork();" in wm_command_block
        and any(
            token in wm_command_block
            for token in ("PostQuitMessage(", "EndDialog(", "DestroyWindow(", "Close();")
        )
    )
    return destroy_quit_ok and (custom_ui_ok or wm_command_ui_ok)


def check_setup_cli_pack_extract(setup_src: str) -> bool:
    main_fn = compact(extract_function(setup_src, "int WINAPI wWinMain("))
    pack_fn = compact(extract_function(setup_src, "bool Pack("))
    extract_fn = compact(extract_function(setup_src, "bool Extract("))
    pack_pos = main_fn.find('if(args.size()==3&&args[0]==L"--pack")returnPack(args[1],args[2])?0:1;')
    extract_pos = main_fn.find('if(args.size()==2&&args[0]==L"--extract")returnHasPayload()&&Extract(args[1])?0:1;')
    runas_pos = main_fn.find('sei.lpVerb=L"runas";')
    return (
        bool(pack_fn)
        and bool(extract_fn)
        and pack_pos >= 0
        and extract_pos >= 0
        and runas_pos > pack_pos
        and runas_pos > extract_pos
    )


def check_stream_server_round10(server_src: str) -> bool:
    tos_fn = compact(extract_function(server_src, "int StreamDscpTos()"))
    start_fn = compact(extract_function(server_src, "bool StreamServer::Start()"))
    hello_fn = compact(extract_function(server_src, "void StreamServer::HandleHello("))
    prune_fn = compact(extract_function(server_src, "void StreamServer::PruneDeviceState("))
    prune_pos = hello_fn.find(
        "if(m_askedAt.size()>=kMaxDevices&&m_askedAt.find(info.deviceId)==m_askedAt.end())PruneDeviceState(now);")
    insert_pos = hello_fn.find("m_approvalKey[info.deviceId]=NextApprovalKey(bound,info.deviceKey);")
    return (
        "constexprintkDefaultTos=0x88;" in tos_fn
        and "if(a==std::string::npos)returnkDefaultTos;" in tos_fn
        and "if(!end||*end!='\\0'||val>0xFFul)returnkDefaultTos;" in tos_fn
        and "constintdscpTos=StreamDscpTos();" in start_fn
        and "m_socket.SetTos(dscpTos);" in start_fn
        and 'if(dscpTos!=0x88)RC_LOGI("Streamserver:experimentalDSCP/TOSoverride=0x%02X",dscpTos);' in start_fn
        and compact(server_src).count("constexprsize_tkMaxDevices=64;") == 1
        and prune_pos >= 0
        and insert_pos > prune_pos
        and "if(m_approved.find(it->first)==m_approved.end())m_approvalKey.erase(it->first);" in prune_fn
        and "it=(m_askedAt.count(it->first)||m_approved.count(it->first))?std::next(it):m_approvalKey.erase(it);" in prune_fn
        and "if(m_approved.count(it->first))continue;" in prune_fn
        and "if(oldest==m_askedAt.end())break;" in prune_fn
    )


def check_video_sender_round10(sender_src: str) -> bool:
    flag_fn = compact(extract_function(sender_src, "bool ReadEnvFlagDefaultOn(const char* name)"))
    ctor_fn = compact(extract_function(sender_src, "VideoSender::VideoSender("))
    send_fn = compact(extract_function(sender_src, "bool VideoSender::Send("))
    on_fb = compact(extract_function(sender_src, "void VideoSender::OnFeedback("))
    stats_fn = compact(extract_function(sender_src, "VideoSenderStats VideoSender::Stats()"))
    drop_guard_pos = send_fn.find("if(sent==0){")
    commit_pos = send_fn.find("m_frameIndex=nextIndex;")
    drop_block = send_fn[drop_guard_pos:commit_pos] if drop_guard_pos >= 0 and commit_pos > drop_guard_pos else ""
    commit_block = send_fn[commit_pos:] if commit_pos >= 0 else ""
    pace_pos = send_fn.find("if(m_queuePacing){")
    pace_set_pos = send_fn.find("m_packetizer.SetPacingKbps(paceWireKbps);")
    return (
        "char*val=nullptr;" in flag_fn
        and "if(_dupenv_s(&val,nullptr,name)!=0||!val){free(val);returntrue;}" in flag_fn
        and "booloff=val[0]=='0'&&val[1]=='\\0';" in flag_fn
        and "free(val);return!off;" in flag_fn
        and 'm_jointFecBudget=ReadEnvFlagDefaultOn("RINCAST_FEC_JOINT_BUDGET");' in ctor_fn
        and 'm_queuePacing=ReadEnvFlagDefaultOn("RINCAST_QUEUE_PACING");' in ctor_fn
        and "PaceWireRateKbps(paceBase,CurrentFecPercent(),measuredOverhead)" in send_fn
        and "if(m_queuePacing){constdoublescale=QueuePacingScale(m_queueMs.load(std::memory_order_relaxed),m_queueFloorMs.load(std::memory_order_relaxed));paceWireKbps=std::max<uint32_t>(1000u,uint32_t(double(paceWireKbps)*scale+0.5));}" in send_fn
        and pace_pos >= 0
        and pace_set_pos > pace_pos
        and "if(frame.keyframe||lossAnswer){std::lock_guardlossLock(m_lossMutex);m_recoveryArmedNs=0;}" in drop_block
        and "m_lastRecovery=nextIndex;m_lastRecoveryNs=rc::NowNs();m_recoveryArmedNs=0;" in commit_block
        and "constboolpendingOrEncoding=m_lossPending||(m_recoveryArmedNs!=0&&now-m_recoveryArmedNs<inFlightWindowNs);" in on_fb
        and "constboolinFlight=pendingOrEncoding||(m_lastRecovery!=0&&int32_t(fb.lastCompleteFrame-m_lastRecovery)<0&&now-m_lastRecoveryNs<inFlightWindowNs);" in on_fb
        and "if(!inFlight){m_lossPending=true;m_lossGoodFrame=fb.lastGoodFrame;m_recoveryArmedNs=now;keyframeEpisode=true;}" in on_fb
        and "VideoSenderStatss=m_stats;" in stats_fn
        and "framesLost=0" not in stats_fn
    )


def check_client_session_eye_gaze_arbitration(session_src: str) -> bool:
    header_ok = '#include "../stream/eye_gaze_source.h"' in session_src
    on_ext = compact(extract_function(session_src, "void ClientSession::OnExternalGaze("))
    valid_pos = on_ext.find("constboolvalid=(gaze.flags!=0)&&IsFiniteGaze(gaze);")
    guard_pos = on_ext.find("if(valid){", valid_pos if valid_pos >= 0 else 0)
    store_pos = on_ext.find("m_lastExternalGazeNs.store(nowNs,std::memory_order_relaxed);")
    on_ext_ok = (
        valid_pos >= 0
        and guard_pos > valid_pos
        and store_pos > guard_pos
        and on_ext.count("m_lastExternalGazeNs.store(") == 1
        and on_ext.find("m_externalGaze=gaze;") > guard_pos
        and "ReevaluateEyeGaze(nowNs);" in on_ext
    )
    reeval = compact(extract_function(session_src, "void ClientSession::ReevaluateEyeGaze("))
    eye_lock_pos = reeval.find("std::lock_guardeyeLock(m_eyeGazeMutex);")
    main_lock_pos = reeval.find("std::lock_guardlock(m_mutex);")
    reeval_ok = (
        "SelectEyeGaze(in,nowNs)" in reeval
        and eye_lock_pos >= 0
        and main_lock_pos > eye_lock_pos
        and "}std::lock_guardlock(m_mutex);if(m_vr)m_vr->SetGaze(choice.gaze);" in reeval
    )
    packet = compact(extract_function(session_src, "void ClientSession::OnPacket("))
    tracking_ok = (
        "externalFresh" not in packet
        and "500'000'000LL" not in packet
        and "if(builtinG.flags!=0&&IsFiniteGaze(builtinG)){std::lock_guardeyeLock(m_eyeGazeMutex);"
            "m_builtinGaze=builtinG;m_lastBuiltinGazeNs.store(nowNs,std::memory_order_relaxed);}"
            "ReevaluateEyeGaze(nowNs);" in packet
    )
    auto_fn = compact(extract_function(session_src, "void ClientSession::RunAutoTune("))
    auto_ok = (
        "constint64_tlastExternalNs=m_lastExternalGazeNs.load(std::memory_order_relaxed);" in auto_fn
        and "constboolexternalLive=m_externalEyeAllowed.load(std::memory_order_relaxed)&&lastExternalNs>0&&now>=lastExternalNs&&(now-lastExternalNs)<=1'500'000'000LL;"
        in auto_fn
        and "BuildAutoTuneInput(eff,st,m_vr?m_vr->Config():VrStreamConfig{},externalLive);" in auto_fn
    )
    msg_fn = compact(extract_function(session_src, "void ClientSession::HandleMessage(const json& m)"))
    tick_pos = msg_fn.find('if(type=="_tick"){')
    tick_end = msg_fn.find("if(type==", tick_pos + 1) if tick_pos >= 0 else -1
    tick_branch = msg_fn[tick_pos:tick_end] if tick_pos >= 0 and tick_end > tick_pos else ""
    tick_ok = (
        "m_externalEyeAllowed.store(SettingsStore::Get().Snapshot().externalEyeTracking,std::memory_order_relaxed);"
        in tick_branch
        and "ReevaluateEyeGaze(rc::NowNs());" in tick_branch
    )
    return header_ok and on_ext_ok and reeval_ok and tracking_ok and auto_ok and tick_ok


# Phase 2 Track B/C: the device's measured decode budget must reach the resolution-aware
# Auto periphery solver. StartVr resolves the capability profile (same device identity as
# ApplyClientInfo's Layer-3 veto), logs it, and passes safeEncodePxPerSec into the guarded
# builder; the builder takes the budget as a parameter and forwards it to BOTH inner
# BuildVrStreamConfig calls. Unmeasured devices keep 0 (legacy AutoPeriphery).
def check_resolution_budget_session(session_src: str) -> bool:
    start_vr = compact(extract_function(session_src, "void ClientSession::StartVr()"))
    resolve_needle = (
        "constrc::CapabilityProfiledevProfile=rc::ResolveCapabilityProfile({m_hello.model,caps.hevc10,"
        "caps.av1,caps.maxFpsAtMaxRes,caps.panelWidth,caps.panelHeight,caps.androidSdk,caps.decoderStack});"
    )
    call_needle = "externalEyesActive,devProfile.safeEncodePxPerSec);"
    guarded_pos = start_vr.find("BuildVrStreamConfigGuarded(eff,")
    return (
        resolve_needle in start_vr
        and call_needle in start_vr
        and guarded_pos >= 0
        and start_vr.index(resolve_needle) < guarded_pos
        and 'RC_LOGI("VRstream:decodebudget' in start_vr
    )


def check_resolution_budget_config(config_src: str) -> bool:
    guarded = compact(extract_function(config_src, "inline VrStreamBuild BuildVrStreamConfigGuarded("))
    return (
        "uint64_tsafeEncodePxPerSec=0){" in guarded
        and guarded.count("externalEyesActive,safeEncodePxPerSec,") == 2
        and "externalEyesActive,safeEncodePxPerSec,false,allowMultiSlice)" not in guarded
    )


def _auto_foveated_block(config_src: str) -> str:
    body = compact(extract_function(config_src, "inline VrStreamBuild BuildVrStreamConfig("))
    idx = body.find("if(!manualPeriphery&&autoPeriphery>=0.999f)")
    if idx < 0:
        return ""
    open_b = body.find("{", idx)
    if open_b < 0:
        return ""
    depth = 0
    for i in range(open_b, len(body)):
        if body[i] == "{":
            depth += 1
        elif body[i] == "}":
            depth -= 1
            if depth == 0:
                return body[open_b:i + 1]
    return ""


def check_p1_encoder_config(encoder_h: str, encoder_cpp: str, nvenc_src: str, config_src: str,
                            mf_src: str, amf_src: str) -> bool:
    h = compact(encoder_h)
    cpp = compact(encoder_cpp)
    nv = compact(nvenc_src)
    cfg = compact(config_src)
    mf = compact(mf_src)
    amf = compact(amf_src)
    caps_fn = compact(extract_function(encoder_h, "struct EncoderCaps {"))
    probe_fn = compact(extract_function(nvenc_src, "bool NvencProbe("))
    guarded = compact(extract_function(config_src, "inline VrStreamBuild BuildVrStreamConfigGuarded("))
    mf_start = compact(extract_function(mf_src, "void EnsureMfStarted()"))
    auto_block = compact(_auto_foveated_block(config_src))

    return (
        # P1-1: EncoderCaps reports per-codec RPI and the generic-hardware fallback state.
        "boolhevcRpi=false;" in caps_fn
        and "boolav1Rpi=false;" in caps_fn
        and "boolvendorFallback=false;" in caps_fn
        and "boolrefPicInvalidation=false;" not in caps_fn
        and "inlineboolResolveHwFallback(boolwantedHardwareVendor,boolmfHardwareEncoderFound)" in h
        and "inlineboolNvencCanUseRefInvalidation(rc::VideoCodeccodec,booluseSlices,boolsplitFrame,booldriverSupportsRpi)" in h
        and "NV_ENC_CAPS_SUPPORT_REF_PIC_INVALIDATION" in probe_fn
        and "caps.hevcRpi=" in probe_fn
        and "caps.av1Rpi=" in probe_fn
        and "caps.refPicInvalidation=" not in probe_fn
        # P1-4a: MF probe result feeds hwFallback + vendorFallback; no unconditional wantedHw assignment.
        and "constboolmfOk=MfProbe(device,caps);" in cpp
        and "caps.hwFallback=ResolveHwFallback(wantedHw,mfOk);" in cpp
        and "caps.vendorFallback=wantedHw&&mfOk;" in cpp
        and "caps.hwFallback=wantedHw;" not in cpp
        # P1-1: ResolveRpiActive defined, reads the per-codec cap, invoked from guarded builds; no hardcoded false.
        and "inlineboolResolveRpiActive(constEncoderCaps&enc,constClientCaps&dec,rc::VideoCodeccodec)" in cfg
        and "constboolcodecRpi=(codec==rc::VideoCodec::AV1)?enc.av1Rpi:enc.hevcRpi;" in cfg
        and guarded.count("ResolveRpiActive(enc,dec,") == 2
        and "safeEncodePxPerSec,false,allowMultiSlice)" not in guarded
        # P1-2: the 1:1 auto branch drops the residual foveated QP-delta map flag.
        and "cfg.foveated=false;" in auto_block
        # P1-4b: MF startup is an atomic-flag double-checked retryable, not a one-shot static.
        and "if(!(caps.h264||caps.hevc||caps.av1))returnfalse;" in mf
        and "std::atomic<bool>g_mfStarted{false};" in mf
        and "g_mfStarted.load(std::memory_order_acquire)" in mf_start
        and "g_mfStarted.store(true,std::memory_order_release)" in mf_start
        and "SUCCEEDED(MFStartup(" in mf_start
        and "staticboolstarted=" not in mf
        # P1-4c: AMF last-need-more-input flag is an atomic.
        and "std::atomic<bool>m_lastNeedMoreInput{false};" in amf
        and "boolm_lastNeedMoreInput=false;" not in amf
    )


# Log verbosity tiers (Settings::logLevel + rc::msg::kLogControl): the whole feature is
# wiring - deleting any single link silently reverts to "one tier, everything on" while
# every other gate stays green, so each link gets its own pin and negative mutation.
def check_log_verbosity_wiring_session(session_src: str) -> bool:
    server_info = compact(extract_function(session_src, "void ClientSession::SendServerInfo("))
    send_log = compact(extract_function(session_src, "void ClientSession::SendLogControl("))
    send_ctl = compact(extract_function(session_src, "void ClientSession::SendControl("))
    hmd_log = compact(extract_function(session_src, "void ClientSession::HandleHmdLog("))
    expected_send_body = (
        "{constSettingss=SettingsStore::Get().Snapshot();"
        'SendControl({{"type",rc::msg::kLogControl},{"record",s.recordLogs},{"level",std::clamp(s.logLevel,0,2)}});}'
    )
    return (
        "SendControl(info);SendLogControl();}" in server_info
        and 'if (type == "_logControl") return SendLogControl();' in session_src
        and send_log.endswith(expected_send_body)
        and send_log.count("SettingsStore::Get().Snapshot()") == 1
        and send_log.count("SendControl(") == 1
        and "m_connection->SendControl(message.dump(" in send_ctl
        and "kLogControl" not in send_ctl
        and "logfilter::FilterHmdLogChunk(text,pc.logLevel,sink.carry,last)" in hmd_log
        and 'if (changed.contains("recordLogs") || changed.contains("logLevel"))' in session_src
        and 'Enqueue(json{{"type", "_logControl"}});' in session_src
        and "std::filesystem::file_size(logPath,ec)" in hmd_log
        and "sink.bytes=ec?0:static_cast<size_t>(existingBytes);" in hmd_log
    )


def check_log_verbosity_wiring_app(app_src: str) -> bool:
    # Round-2 P1-2: scoped + ordered pins, not a content-blind window. The publish must live
    # in the setSettings handler, AFTER the persisted g_recordLogs publish and BEFORE
    # ApplySettingSideEffects(changes), and must not survive inside ApplySettingSideEffects
    # (whose double-failure early return would skip it - the original P2-5 bug).
    sink = compact(extract_function(app_src, "void FileLogSink("))
    handler = compact(extract_function(app_src, "void App::HandleUiMessage("))
    side = compact(extract_function(app_src, "std::string App::ApplySettingSideEffects("))
    pub = ("g_logLevel.store(logfilter::ClampDetail(SettingsStore::Get().Snapshot().logLevel),"
           "std::memory_order_relaxed);")
    rec_pub = "g_recordLogs.store(rec,std::memory_order_relaxed);"
    call = "ApplySettingSideEffects(changes);"
    return (
        "if(!logfilter::KeepsOwnLine(g_logLevel.load(std::memory_order_relaxed),level,text))return;" in sink
        and 0 <= handler.find(rec_pub) < handler.find(pub) < handler.find(call)
        and "g_logLevel.store(" not in side
    )


def check_log_verbosity_wiring_headset(hmd_app_src: str) -> bool:
    pump = compact(extract_function(hmd_app_src, "void App::PumpHmdLog("))
    ctrl = compact(extract_function(hmd_app_src, "void App::HandleControl("))
    # Round-4 Chain B B4-1 (P2): scope strictly to the kLogControl branch, not the whole
    # 218-line HandleControl function, so moving the logic/warning into another branch fails.
    branch = extract_function(ctrl, "elseif(type==rc::msg::kLogControl){")
    warn_sig = "if(req.recordMalformed||req.levelMalformed)RC_LOGW("
    warn_pos = branch.find(warn_sig)
    warn_end = branch.find(");", warn_pos) if warn_pos >= 0 else -1
    warn_args = branch[warn_pos + len(warn_sig):warn_end] if warn_end > warn_pos else ""
    return (
        "if(!m_logRecord.load(std::memory_order_relaxed))return;" in pump
        and bool(branch)
        and "rv::FileLogSetPolicy(record,level);" in branch
        # Round-3 P1-1: the "log.control" parse decision (missing vs present-but-wrong-type, and
        # which of them is a malformed field the caller must warn about) was extracted out of this
        # branch into the pure rv::ResolveLogControl in app/log_policy.h, so that - not the
        # ClampLogLevel call it used to make inline - is what has to be wired here. The clamp still
        # happens; it happens inside ResolveLogControl and is asserted by tools/headset-tests'
        # 18-shape matrix.
        and "rv::ResolveLogControl(" in branch
        # Round-3 Chain B F1 (P2) + Round-4 B4-2 (P3): pin the malformed-field warning branch and
        # require both flags in order and un-negated in the RC_LOGW call arguments.
        and warn_pos >= 0
        and ",int(req.recordMalformed),int(req.levelMalformed),record?1:0,level" in warn_args
    )


def check_log_verbosity_wiring_filelog(hmd_file_log_src: str) -> bool:
    sink = compact(extract_function(hmd_file_log_src, "void Sink("))
    return (
        "if(g_logRecord.load(std::memory_order_relaxed)&&"
        "ShouldWriteLogLine(g_logLevel.load(std::memory_order_relaxed),level)){" in sink
    )


# The complete INFO->DEBUG demotion list of the log-verbosity tiers (review P2-b): every
# demoted line is pinned at the macro level with its exact occurrence count, so silently
# reverting any one of them re-opens the firehose and this gate goes red. FIX-14's
# `rc fov cmp` line is included on purpose; nothing is implicitly exempt.
# Exact source text of the handler publish (round-2 P1-2 mutations splice with it).
LOG_STORE_TEXT = ('        g_logLevel.store(logfilter::ClampDetail(SettingsStore::Get().Snapshot().logLevel),\n'
                  '                         std::memory_order_relaxed);\n')

LOG_TELEMETRY_DEMOTIONS = [
    ("sender", 'RC_LOGD("Stream %u throughput:', 2),
    ("sender", 'RC_LOGD("Stream %u latency:', 1),
    ("vr", 'RC_LOGD("rc diag 1s:', 1),
    ("vr", 'RC_LOGD("rc diag 1s lost:', 1),
    ("vr", 'RC_LOGD("rc motion 1s:', 1),
    ("hmd_app", 'RC_LOGD("%s", cmp);', 1),
    ("hmd_app", 'RC_LOGD("rc vr diag 1s:', 1),
    ("stream_client", 'RC_LOGD("rc vr rx 1s:', 1),
]


def check_log_telemetry_demotions(sender_src, vr_src, hmd_app_src, stream_client_src) -> bool:
    srcs = {"sender": sender_src, "vr": vr_src, "hmd_app": hmd_app_src,
            "stream_client": stream_client_src}
    for key, needle, count in LOG_TELEMETRY_DEMOTIONS:
        src = srcs[key]
        if src.count(needle) != count:
            return False
        if src.count(needle.replace("RC_LOGD(", "RC_LOGI(", 1)) != 0:
            return False
    return True


def check_client_session_round10(session_src: str) -> bool:
    msg_fn = compact(extract_function(session_src, "void ClientSession::HandleMessage(const json& m)"))
    stop_vr = compact(extract_function(session_src, "void ClientSession::StopVr()"))
    status_fn = compact(extract_function(session_src, "json ClientSession::StatusJson()"))
    profile_pos = msg_fn.find('if(type=="_profile")returnScheduleVideoRestart(true,true);')
    rebuild_pos = msg_fn.find('if(type=="_vrRebuild")returnScheduleVideoRestart(true,false);')
    delta_pos = msg_fn.find("constuint32_tframesLostDelta=")
    stat_pos = msg_fn.find('stats["vr"]={')
    status_snap_pos = status_fn.find("constSettingspcStatus=SettingsStore::Get().Snapshot();")
    status_lock_pos = status_fn.find("std::lock_guardlock(m_mutex);")
    autoscale_pos = status_fn.find(
        'j["vr"]["autoscaleLevel"]=(pcStatus.l7Autoscale&&!j["headsetFoveaEffective"].get<bool>())?json(m_autoscale.Pct()):json(nullptr);')
    return (
        profile_pos >= 0
        and rebuild_pos > profile_pos
        and "constboolvrFoveated=m_vr&&m_vr->Config().foveatedEyeWidth>0&&m_vr->Config().foveatedEyeHeight>0;" in msg_fn
        and "if(vrLive&&!vrFoveated&&(pcAuto.l7Autoscale||pcAuto.encodeScalePct==0))" in msg_fn
        and 'if(r.changed){m_autoTune.NoteLadderStep(rc::NowNs());EnqueueLocked(json{{"type","_vrRebuild"}});}' in msg_fn
        and "constuint32_tframesLostDelta=s.framesLost>=m_lastFramesLostSent?s.framesLost-m_lastFramesLostSent:s.framesLost;" in msg_fn
        and "m_lastFramesLostSent=s.framesLost;" in msg_fn
        and delta_pos >= 0
        and stat_pos > delta_pos
        and '"framesLost",framesLostDelta' in msg_fn
        and "m_lastFramesLostSent=0;" in stop_vr
        and status_snap_pos >= 0
        and status_lock_pos > status_snap_pos
        and autoscale_pos > status_lock_pos
        and "SettingsStore::Get().Snapshot()" not in status_fn[status_lock_pos:]
    )


def check_nvenc_round10(nvenc_src: str) -> bool:
    init_fn = compact(extract_function(nvenc_src, "bool Init(ID3D11Device* device, const EncoderConfig& config)"))
    encode_fn = compact(extract_function(nvenc_src, "bool Encode(ID3D11Texture2D* input, bool forceKeyframe, EncodedFrame& out)"))
    lower_fn = compact(extract_function(nvenc_src, "bool LowerPreset() override"))
    destroy_fn = compact(extract_function(nvenc_src, "void DestroyLocked()"))
    has_frame_pos = encode_fn.find("m_hasEncodedFrame=true;")
    clear_pos = encode_fn.find("m_forceNextIdr=false;", has_frame_pos if has_frame_pos >= 0 else 0)
    return (
        "rc.multiPass=m_config.twoPass?NV_ENC_TWO_PASS_QUARTER_RESOLUTION:NV_ENC_MULTI_PASS_DISABLED;" in init_fn
        and "autoTwoPass" not in init_fn
        and init_fn.count("rc.multiPass=") == 1
        and "rc.aqStrength=m_config.foveated?6u:8u;" in init_fn
        and "constboolcanTemporalAq=m_config.desktop&&GetCap(m_encoder,codec,NV_ENC_CAPS_SUPPORT_TEMPORAL_AQ)!=0;" in init_fn
        and "rc.enableTemporalAQ=canTemporalAq?1:0;" in init_fn
        and "constboolidr=forceKeyframe||m_forceNextIdr||!m_hasEncodedFrame;" in encode_fn
        and "if(idr)pic.encodePicFlags=NV_ENC_PIC_FLAG_FORCEIDR|NV_ENC_PIC_FLAG_OUTPUT_SPSPPS;" in encode_fn
        and encode_fn.count("m_forceNextIdr=true;") == 5
        and encode_fn.count("if(forceKeyframe)m_forceNextIdr=true;") == 2
        and has_frame_pos >= 0
        and clear_pos > has_frame_pos
        and "m_hasEncodedFrame=false;" in destroy_fn
        and "m_forceNextIdr=false;" in destroy_fn
        and "constintnext=NextLowerPreset(previous);" in lower_fn
        and "nvEncReconfigureEncoder" not in lower_fn
        and "refusingin-placereconfigure" in lower_fn
    )


def check_mf_round10(mf_src: str) -> bool:
    encode_fn = compact(extract_function(mf_src, "bool Encode(ID3D11Texture2D* input, bool forceKeyframe, EncodedFrame& out)"))
    recover_fn = compact(extract_function(mf_src, "void RecoverAfterStall()"))
    shutdown_fn = compact(extract_function(mf_src, "void ShutdownLocked()"))
    drain_fn = compact(extract_function(mf_src, "bool DrainOutput()"))
    code = compact(mf_src)
    process_input_pos = encode_fn.find("if(FAILED(m_transform->ProcessInput(0,sample.Get(),0))){")
    first_clear_pos = encode_fn.find("m_forceNextKeyframe=false;")
    return (
        "constboolwantKeyframe=m_frameCount==0||m_forceNextKeyframe;" in encode_fn
        and "constint64_tinputDeadlineNs=rc::NowNs()+kInputDeadlineNs;" in encode_fn
        and "constint64_toutputDeadlineNs=rc::NowNs()+kOutputDeadlineNs;" in encode_fn
        and encode_fn.count("RecoverAfterStall();") >= 4
        and "if(FAILED(m_transform->ProcessInput(0,sample.Get(),0))){RecoverAfterStall();returnfalse;}m_forceNextKeyframe=false;m_frameCount++;" in encode_fn
        and process_input_pos >= 0
        and first_clear_pos > process_input_pos
        and "staticconstexprint64_tkInputDeadlineNs=200'000'000LL;" in code
        and "staticconstexprint64_tkOutputDeadlineNs=200'000'000LL;" in code
        and "constboolcanPrime=(!m_hasEmittedOutput&&m_needInput>0&&m_primingSubmitted<2);" in encode_fn
        and "m_pendingInputs.push_back({primeTime,ts==0?~uint64_t(0):ts,true,false});" in encode_fn
        and "m_primingSubmitted++;" in encode_fn
        and "if(!frame.data.empty()){frame.timestamp=matched?meta.frameTs:(m_frameCount>0?m_frameCount-1:0);" in drain_fn
        and "m_readyOutputs.push_back(std::move(frame));m_hasEmittedOutput=true;" in drain_fn
        and "m_transform->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH,0);m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM,0);m_pendingInputs.clear();m_readyOutputs.clear();m_needInput=0;m_hasEmittedOutput=false;m_primingSubmitted=0;m_timestamp=0;m_frameCount=0;m_forceNextKeyframe=true;" in recover_fn
        and "m_frameCount=0;" in shutdown_fn
        and "m_forceNextKeyframe=false;" in shutdown_fn
        and "m_pendingInputs.clear();" in shutdown_fn
        # T2.4: per-thread MTA RAII in probe/init; the MF backend label is only written on a hit.
        and code.count("MtaComInitcom;") == 2
        and "if(!(caps.h264||caps.hevc||caps.av1))returnfalse;" in code
        and "caps.backend=\"mf\";" in code
    )


def check_amf_round10(amf_src: str) -> bool:
    encode_fn = compact(extract_function(amf_src, "bool Encode(ID3D11Texture2D* input, bool forceKeyframe, EncodedFrame& out)"))
    drain_fn = compact(extract_function(amf_src, "void DrainPendingOutputs()"))
    qtimeout_fn = compact(extract_function(amf_src, "const wchar_t* QueryTimeoutProperty() const"))
    code = compact(amf_src)
    drain_loop = "for(inti=0;i<8;i++){amf::AMFDataPtrpending;if(m_encoder->QueryOutput(&pending)!=AMF_OK||!pending)break;}"
    zero_pos = drain_fn.find("SetProperty(timeoutProp,int64_t(0));")
    loop_pos = drain_fn.find(drain_loop)
    restore_pos = drain_fn.find("SetProperty(timeoutProp,int64_t(kQueryTimeoutMs));")
    return (
        "#include <thread>" not in amf_src
        and "if(attachedRoi&&res!=AMF_OK&&res!=AMF_NEED_MORE_INPUT&&res!=AMF_INPUT_FULL){" in encode_fn
        and 'if(res==AMF_INPUT_FULL){RC_LOGW("AMF:SubmitInputinputqueuefull;drainingpendingoutputandretryingasIDR");DrainPendingOutputs();if(!requestedKeyframe){requestedKeyframe=true;keyframe=true;ApplyKeyframeProperties(surface);}applyLtr(surface);res=m_encoder->SubmitInput(surface);}' in encode_fn
        and 'if(res!=AMF_OK&&res!=AMF_NEED_MORE_INPUT){RC_LOGW("AMF:SubmitInputfailed(%d)",int(res));m_encoder->Flush();DrainAfterFlush();m_forceNextKeyframe=true;returnfalse;}' in encode_fn
        and "constint64_tstartNs=rc::NowNs();constint64_tdeadline=startNs+int64_t(kQueryTimeoutMs)*1'000'000;while(rc::NowNs()<deadline){" in encode_fn
        and "if(rc::NowNs()-startNs<kFastYieldNs)SwitchToThread();elserc::SleepMs(1);" in encode_fn
        and drain_loop in drain_fn
        and "constwchar_t*timeoutProp=QueryTimeoutProperty();" in drain_fn
        and "if(timeoutProp)m_encoder->SetProperty(timeoutProp,int64_t(0));" in drain_fn
        and "if(timeoutProp)m_encoder->SetProperty(timeoutProp,int64_t(kQueryTimeoutMs));" in drain_fn
        and zero_pos >= 0
        and loop_pos > zero_pos
        and restore_pos > loop_pos
        and "caserc::VideoCodec::H264:returnAMF_VIDEO_ENCODER_QUERY_TIMEOUT;" in qtimeout_fn
        and "caserc::VideoCodec::HEVC:returnAMF_VIDEO_ENCODER_HEVC_QUERY_TIMEOUT;" in qtimeout_fn
        and "caserc::VideoCodec::AV1:returnAMF_VIDEO_ENCODER_AV1_QUERY_TIMEOUT;" in qtimeout_fn
        and "returnnullptr;" in qtimeout_fn
        and "staticconstexprintkQueryTimeoutMs=100;" in code
        and "staticconstexprint64_tkFlushDrainTimeoutNs=200'000'000LL;" in code
        and "staticconstexprint64_tkFastYieldNs=1'500'000LL;" in code
        and "staticconstexprsize_tkRoiPoolSize=3;" in code
        # AMF HEVC LTR loss recovery (ported from upstream): VR-only enable, every frame
        # marked into a rotating long-term slot, InvalidateAfter pins the newest intact
        # slot and frees the rest, and a confirmed submit refreshes the slot bookkeeping.
        and "m_ltr=!m_config.desktop&&m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_MAX_LTR_FRAMES,int64_t(kLtrFrames))==AMF_OK&&m_encoder->SetProperty(AMF_VIDEO_ENCODER_HEVC_LTR_MODE,int64_t(AMF_VIDEO_ENCODER_HEVC_LTR_MODE_RESET_UNUSED))==AMF_OK;" in code
        and "boolInvalidateAfter(uint64_ttimestamp)override{" in code
        and "if(m_ltrKept[i]!=kLtrNone&&m_ltrKept[i]<=timestamp&&(best<0||m_ltrKept[i]>m_ltrKept[best]))best=i;" in code
        and "if(!keyframe&&m_recoverFrom>=0)s->SetProperty(AMF_VIDEO_ENCODER_HEVC_FORCE_LTR_REFERENCE_BITFIELD,int64_t(1)<<m_recoverFrom);" in encode_fn
        and "s->SetProperty(AMF_VIDEO_ENCODER_HEVC_MARK_CURRENT_WITH_LTR_INDEX,int64_t(ltrSlot));" in encode_fn
        and "if(keyframe)std::fill(std::begin(m_ltrKept),std::end(m_ltrKept),kLtrNone);" in encode_fn
        and "m_recoverFrom=-1;" in encode_fn
    )


def check_stream_config_round10(config_src: str) -> bool:
    build_fn = compact(extract_function(config_src, "inline VrStreamBuild BuildVrStreamConfig("))
    req_pos = build_fn.find("cfg.foveaPeripheryRequested=std::isfinite(chosenPeriphery)?chosenPeriphery:autoPeriphery;")
    clamp_pos = build_fn.find(
        "constfloatperiphery=std::isfinite(chosenPeriphery)?std::clamp(chosenPeriphery,rc::bounds::kFoveaPeripheryMin,rc::bounds::kFoveaPeripheryMax):rc::bounds::kFoveaPeripheryMin;")
    assign_pos = build_fn.find("cfg.foveaPeriphery=periphery;")
    # D3: a manual 1:1 periphery takes the same no-squeeze skip as the auto 1:1 tier.
    manual_skip = "manualPeriphery&&std::isfinite(chosenPeriphery)&&chosenPeriphery>=0.999f" in build_fn
    return req_pos >= 0 and clamp_pos > req_pos and assign_pos > clamp_pos and manual_skip


def check_vr_stream_meta_fifo(vr_src: str) -> bool:
    fn = compact(extract_function(vr_src, "void VrStream::RunEncoder()"))
    branch = compact(
        "if (primingOutput && firstJobMeta) {\n"
        "            matched = *firstJobMeta;\n"
        "            matched.motionQueued = false;  // already consumed on the first output; don't wait twice\n"
        "        } else if (!pendingMeta.empty()) {\n"
        "            while (pendingMeta.size() > 1 && pendingMeta.front().encodeSeq < out.timestamp)\n"
        "                pendingMeta.pop_front();\n"
        "            matched = std::move(pendingMeta.front());\n"
        "            pendingMeta.pop_front();\n"
        "        } else if (firstJobMeta) {\n"
        "            matched = *firstJobMeta;\n"
        "        }")
    push_pos = fn.find("pendingMeta.push_back(std::move(encoded));")
    first_pos = fn.find("if(!firstJobMeta)firstJobMeta=pendingMeta.back();")
    branch_pos = fn.find(branch)
    attach_pos = fn.find(compact(
        "rc::AttachMotionField(m_config.motionField, m_motionResults, matched.frameIndex, matched.headsetTargetNs,"))
    send_pos = fn.find("send.frameIndex=static_cast<uint32_t>(matched.frameIndex);")
    return (
        bool(fn)
        and "structPendingEncoded{" in fn
        and "uint64_tencodeSeq=0;" in fn
        and "std::deque<PendingEncoded>pendingMeta;" in fn
        and "std::optional<PendingEncoded>firstJobMeta;" in fn
        and "uint64_tnextEncodeSeq=0;" in fn
        and push_pos >= 0
        and "encoded.encodeSeq=nextEncodeSeq++;" in fn
        and first_pos > push_pos
        and branch_pos > first_pos
        and fn.count("pendingMeta.clear();firstJobMeta.reset();") >= 3
        and "nextEncodeSeq=0;pendingMeta.clear();firstJobMeta.reset();encoder.reset();encoder=CreateEncoder(device," in fn
        and "restartingtheencoder\");}nextEncodeSeq=0;pendingMeta.clear();firstJobMeta.reset();encoder.reset();continue;" in fn
        and "appliedPreset=next;nextEncodeSeq=0;pendingMeta.clear();firstJobMeta.reset();encoder.reset();presetEncodeMs.clear();" in fn
        and attach_pos > branch_pos
        and send_pos > branch_pos
        and "frameMeta=std::move(matched.meta);" in fn
        and "WaitForMotionField(matched.frameIndex,matched.headsetTargetNs,rc::NsToMs(encEnd-encStart));" in fn
        and "send.predictedDisplayPcNs=matched.predictedDisplayPcNs;" in fn
        and "send.submitToJobNs=matched.submitToJobNs;" in fn
        and "send.frameIndex=static_cast<uint32_t>(job.frameIndex)" not in fn
    )


def check_motion_wait_and_pacing_batch(vr_src: str, vr_h_src: str, cc_src: str, desktop_src: str,
                                       driver_src: str, timer_h_src: str,
                                       motion_h_src: str, fovea_h_src: str) -> bool:
    wait_fn = compact(extract_function(vr_src, "void VrStream::WaitForMotionField("))
    place_fn = compact(extract_function(vr_src, "void VrStream::PlaceFovea("))
    budget_h = compact(motion_h_src)
    fovea_h = compact(fovea_h_src)
    hold_fn = compact(extract_function(vr_src, "int64_t VrStream::WaitForEncoder("))
    pj_start = vr_src.find("const auto publishJob = [&] {")
    pj_end = vr_src.find("if (EarlyJobHandoff())", pj_start) if pj_start >= 0 else -1
    job_fn = compact(vr_src[pj_start:pj_end]) if pj_start >= 0 and pj_end > pj_start else ""
    convert_fn = compact(extract_function(cc_src, "bool ColorConverter::Convert("))
    init_fn = compact(extract_function(cc_src, "bool ColorConverter::Init("))
    ps_uv = compact(cc_src[cc_src.find("float2 psUV("):cc_src.find("float2 psUV(") + 900])
    tonemap = compact(cc_src[cc_src.find("float3 ToSdrSrgb("):cc_src.find("float3 SampleSdrRgb(")])
    shift_pos = ps_uv.find("uv.x-=0.5*invSize.x;")
    stereo_pos = ps_uv.find("if(isStereo>0.5)")
    return (
        "MotionReadbackWaitBudgetMs(m_config.fps,encodeMs,jobPending)" in wait_fn
        and "budgetMs<=0.0)return;" in wait_fn
        and "m_jobSinceNs.load(std::memory_order_relaxed)!=0" in wait_fn
        and "std::chrono::microseconds" in wait_fn
        and "m_motionSyncCv.notify_all();" in job_fn
        and "m_motionWaiters.load(std::memory_order_acquire)>0" in job_fn
        and "EnvDisabledByZero(\"RINCAST_MOTION_IDLE_GATE\")" in vr_src
        and "EnvDisabledByZero(\"RINCAST_EARLY_JOB_HANDOFF\")" in vr_src
        and "voidWaitForMotionField(uint64_tframeIndex,uint64_theadsetTargetNs,doubleencodeMs);" in compact(vr_h_src)
        and "m_holdTimer.ArmRelativeNs(" in hold_fn
        and "WaitForMultipleObjects(" in hold_fn
        and "pollMotion&&pollMotion()" in hold_fn
        and "CREATE_WAITABLE_TIMER_HIGH_RESOLUTION" in timer_h_src
        and "thread_localrc::HighResTimertimer;" in compact(driver_src)
        and "SleepUntilNs(nextVsync,300'000,&m_running);" in compact(driver_src)
        and "floatpeak=max(c.r,max(c.g,c.b));" in tonemap
        and "c*=target/peak;" in tonemap
        and "lerp(c,shoulder,step(kKnee,c))" not in tonemap
        and 0 <= shift_pos < stereo_pos
        and "Ign(p+float2(17.0,31.0))" in compact(cc_src)
        and "i.pos.xy+extraParams.zw" in compact(cc_src)
        and "D3D11_USAGE_DYNAMIC" in init_fn
        and "D3D11_CPU_ACCESS_WRITE" in init_fn
        and "D3D11_MAP_WRITE_DISCARD" in convert_fn
        and "ctx->Map(cb,0,D3D11_MAP_WRITE_DISCARD" in convert_fn
        and "ctx->Unmap(cb,0);" in convert_fn
        and "std::atomic<uint32_t>g_ditherPhase{0};" in compact(cc_src)
        and "m_bridge->VendorId()==0x1002" in compact(vr_src)
        and "gpu.vendorId==0x1002" in compact(desktop_src)
        and "m_saccadeGate[eye].Confirm(rawSaccade,target[0],target[1]," in place_fn
        and place_fn.count("m_saccadeGate[eye].Reset();") >= 2
        and "if(jobPending)return0.0;" in budget_h
        and "0.45*(1000.0/safeFps)" in budget_h
        and "structFoveaSaccadeGate" in fovea_h
        and "cosDir>=0.7f" in fovea_h
    )


def check_client_session_round101(session_src: str) -> bool:
    sync_s = "std::lock_guardsyncLock(m_syncMutex);"
    mutex_s = "std::lock_guardlock(m_mutex);"
    unlock_s = "lock.unlock();"
    relock_s = "lock.lock();"
    msg_fn = compact(extract_function(session_src, "void ClientSession::HandleMessage(const json& m)"))
    k = msg_fn.find("if(type==rc::msg::kStats){")
    snap_pos = msg_fn.find("constSettingspcAuto=SettingsStore::Get().Snapshot();", k) if k >= 0 else -1
    lock_pos = msg_fn.find("std::unique_locklock(m_mutex);", k) if k >= 0 else -1
    call_pos = msg_fn.find("RunAutoTune(lock,pcAuto);", k) if k >= 0 else -1
    kstats_ok = (
        k >= 0
        and snap_pos > k
        and lock_pos > snap_pos
        and call_pos > lock_pos
        and "SettingsStore::Get()" not in msg_fn[lock_pos:]
    )
    auto_fn = compact(extract_function(session_src, "void ClientSession::RunAutoTune("))
    cbr_start = auto_fn.find("caserc::AutoAction::CbrOff:")
    fovea_start = auto_fn.find("caserc::AutoAction::FoveaOn:")
    profile_start = auto_fn.find("caserc::AutoAction::ProfileDown:")
    cbr_case = auto_fn[cbr_start:fovea_start] if 0 <= cbr_start < fovea_start else ""
    fovea_case = auto_fn[fovea_start:profile_start] if 0 <= fovea_start < profile_start else ""
    cbr_update = compact("saved = SettingsStore::Get().Update([](Settings& s) { s.qualityProfileCbr = false; });")
    saved_guard = compact("if (!saved) return;")
    push_ui = compact('EnqueueLocked(json{{"type", "_pushUi"}});')
    cbr_ok = (
        unlock_s in cbr_case
        and sync_s in cbr_case
        and cbr_update in cbr_case
        and cbr_case.index(unlock_s) < cbr_case.index(sync_s) < cbr_case.index(cbr_update)
        and relock_s in cbr_case[cbr_case.index(cbr_update):]
        and cbr_case.index(cbr_update) < cbr_case.index(relock_s)
        and saved_guard in cbr_case[cbr_case.index(relock_s):]
        and push_ui in cbr_case[cbr_case.index(relock_s):]
        and cbr_case.index(relock_s) < cbr_case.index(push_ui)
    )
    enable_call = compact("EnableAutoFoveationLocked();")
    server_info = compact('EnqueueLocked(json{{"type", "_serverInfo"}});')
    fovea_ok = (
        unlock_s in fovea_case
        and sync_s in fovea_case
        and enable_call in fovea_case
        and fovea_case.index(unlock_s) < fovea_case.index(sync_s) < fovea_case.index(enable_call)
        and relock_s in fovea_case[fovea_case.index(enable_call):]
        and fovea_case.index(enable_call) < fovea_case.index(relock_s)
        and server_info in fovea_case[fovea_case.index(relock_s):]
        and saved_guard in fovea_case[fovea_case.index(relock_s):]
        and push_ui in fovea_case[fovea_case.index(relock_s):]
        and fovea_case.index(relock_s)
        < fovea_case.index(saved_guard)
        < fovea_case.index(server_info)
        < fovea_case.index(push_ui)
    )
    auto_tune_ok = "SettingsStore::Get().Snapshot()" not in auto_fn and cbr_ok and fovea_ok
    enable_fn = compact(extract_function(session_src, "bool ClientSession::EnableAutoFoveationLocked()"))
    enable_ok = (
        mutex_s in enable_fn
        and "SettingsStore::Get().Update(" in enable_fn
        and "returnfalse;" in enable_fn
        and "throw" not in enable_fn
        and enable_fn.index("SettingsStore::Get().Update(") < enable_fn.index("returnfalse;") < enable_fn.index(mutex_s)
    )
    adopt_fn = compact(extract_function(session_src, "bool ClientSession::AdoptHeadsetOwnedSettings()"))
    adopt_ok = (
        sync_s in adopt_fn
        and mutex_s in adopt_fn
        and "SettingsStore::Get()" not in adopt_fn
        and adopt_fn.index(sync_s) < adopt_fn.index("returnAdoptHeadsetOwnedSettingsLocked(settings,owned);")
        and adopt_fn.index(sync_s) < adopt_fn.index(mutex_s)
    )
    own_fn = compact(extract_function(session_src, "void ClientSession::OwnSyncedSettings(const json& changed)"))
    own_ok = (
        sync_s in own_fn
        and mutex_s in own_fn
        and "SettingsStore::Get().Update(" in own_fn
        and "SettingsStore::Get().Snapshot()" in own_fn
        and own_fn.index(sync_s) < own_fn.index("SettingsStore::Get().Update(") < own_fn.index(mutex_s)
        and own_fn.index("SettingsStore::Get().Snapshot()") < own_fn.index(mutex_s)
    )
    apply_fn = compact(extract_function(session_src, "bool ClientSession::ApplyClientInfo(const json& m)"))
    apply_lock = apply_fn.find(mutex_s)
    apply_adopt = apply_fn.find("if(!AdoptHeadsetOwnedSettingsLocked(settings,owned))returnfalse;")
    apply_ok = (
        sync_s in apply_fn
        and "if(!ValidSettingsUpdateEnvelope(m,m_pcKeyRevisions))returnfalse;" in apply_fn
        and apply_fn.index(sync_s) < apply_fn.index("if(!ValidSettingsUpdateEnvelope(m,m_pcKeyRevisions))returnfalse;")
        and "SettingsStore::Get()" not in apply_fn
        and apply_lock >= 0
        and apply_adopt >= 0
        and apply_lock > apply_adopt
        and "m_settings=std::move(settings);" in apply_fn
        and "m_pcKeyRevisions[" not in apply_fn
        and "m_pcKeyRevisions.find(key)" in apply_fn
    )
    owned_json_fn = compact(extract_function(session_src, "json ClientSession::OwnedSettingsJson(json* revisions)"))
    owned_json_ok = (
        "m_pcKeyRevisions[" not in owned_json_fn
        and "m_pcKeyRevisions.find(k)" in owned_json_fn
    )
    ui_fn = compact(extract_function(session_src, "json ClientSession::SyncedSettingsForUi()"))
    ui_ok = (
        sync_s in ui_fn
        and mutex_s in ui_fn
        and "SettingsStore::Get().Snapshot();" in ui_fn
        and ui_fn.index(sync_s) < ui_fn.index("SettingsStore::Get().Snapshot();") < ui_fn.index(mutex_s)
    )
    choose_fn = compact(extract_function(session_src, "rc::VideoCodec ClientSession::ChooseCodec(bool forVr, const Settings& pc) const"))
    desktop_fn = compact(extract_function(session_src, "void ClientSession::StartDesktop("))
    vr_fn = compact(extract_function(session_src, "void ClientSession::StartVr()"))
    choose_ok = (
        "SettingsStore::Get()" not in choose_fn
        and 'if(pref=="auto")pref=pc.codec;' in choose_fn
        and "defaultCodec=ChooseCodec(false,pc);" in desktop_fn
        and "codec=ChooseCodec(true,pc);" in vr_fn
    )
    status_fn = compact(extract_function(session_src, "json ClientSession::StatusJson()"))
    gate = compact('j["vr"]["autoscaleLevel"] = (pcStatus.l7Autoscale && !j["headsetFoveaEffective"].get<bool>()) ? json(m_autoscale.Pct()) : json(nullptr);')
    status_ok = gate in status_fn
    return (
        kstats_ok
        and auto_tune_ok
        and enable_ok
        and adopt_ok
        and own_ok
        and apply_ok
        and owned_json_ok
        and ui_ok
        and choose_ok
        and status_ok
    )



def check_http_guards(http_src: str) -> bool:
    # R33: WinHttpSetOption(WINHTTP_OPTION_DISABLE_FEATURE) must gate sending, and mid-body
    # WinHTTP read errors must reset status to 0 and clear the truncated body rather than
    # returning HTTP 200 with partial JSON/XML. Rename-safe (no local var names bound).
    fn = compact(extract_function(http_src, "HttpResponse HttpRequest("))
    opt_gated = bool(re.search(
        r"BOOL[A-Za-z_]\w*=WinHttpSetOption\([^;]*WINHTTP_OPTION_DISABLE_FEATURE,[^;]*\);[\s\S]*?if\([A-Za-z_]\w*\)[A-Za-z_]\w*=WinHttpSendRequest\(",
        fn,
    ))
    avail_split = (
        bool(re.search(r"if\(!WinHttpQueryDataAvailable\([^;]*\)\)\{", fn))
        and "||avail==0)break;" not in fn
    )
    read_split = (
        bool(re.search(r"if\(!WinHttpReadData\([^;]*\)\)\{", fn))
        and "||read==0)break;" not in fn
    )
    reset_on_err = (
        bool(re.search(r"[A-Za-z_]\w*\.status=0;", fn))
        and bool(re.search(r"[A-Za-z_]\w*\.body\.clear\(\);", fn))
    )
    return bool(fn) and opt_gated and avail_split and read_split and reset_on_err


def check_firewall_guards(fw_src: str) -> bool:
    # R33: (a) RuleInterfaces must check VT_TYPEMASK / VT_VARIANT before casting SAFEARRAY
    # elements to VARIANT*; (b) Query must track USB adapter rules by profile bitmask and
    # apply both all-interface and adapter-scoped block rules (never short-circuiting usbOpen
    # on an unmasked boolean). Rename-safe.
    rif = compact(extract_function(fw_src, "std::vector<std::string> RuleInterfaces("))
    query = compact(extract_function(fw_src, "Status Query("))
    rif_ok = (
        bool(rif)
        and "VT_TYPEMASK" in rif
        and "VT_VARIANT" in rif
        and rif.find("VT_VARIANT") < rif.find("VARIANT*")
    )
    usb_pos = query.find("status.usbOpen=")
    usb_tail = query[usb_pos:] if usb_pos >= 0 else ""
    query_ok = (
        bool(query)
        and bool(re.search(r"\([A-Za-z_]\w*\|[A-Za-z_]\w*\)&~\([A-Za-z_]\w*\|[A-Za-z_]\w*\)", query))
        and "usbRule||" not in usb_tail
        and bool(re.search(r"status\.usbOpen=\([A-Za-z_]\w*&[A-Za-z_]\w*\)==0\|\|\([A-Za-z_]\w*&[A-Za-z_]\w*\)!=0;", usb_tail))
    )
    return rif_ok and query_ok


def check_cloud_client_guards(cloud_src: str) -> bool:
    # R33: (a) Start rejects double-start while m_thread is joinable; (b) Stop unregisters
    # the StreamServer rendezvous handler before joining m_thread; (c) SignIn/Register validate
    # non-empty accessToken+refreshToken and serialize StoreTokens under m_refreshMutex;
    # (d) RefreshTokens validates non-empty accessToken before StoreTokens; (e) SignOut clears
    # m_accessExpiresNs, m_lastError, m_registeredName and notifies m_cv; (f) every m_cv.wait_for
    # in Run() is stop-responsive (predicate or a preceding in-scope !m_running break). Rename-safe.
    start_fn = compact(extract_function(cloud_src, "bool CloudClient::Start("))
    stop_fn = compact(extract_function(cloud_src, "void CloudClient::Stop("))
    signin_fn = compact(extract_function(cloud_src, "std::string CloudClient::SignIn("))
    reg_fn = compact(extract_function(cloud_src, "std::string CloudClient::Register("))
    signout_fn = compact(extract_function(cloud_src, "void CloudClient::SignOut("))
    refresh_fn = compact(extract_function(cloud_src, "bool CloudClient::RefreshTokens("))
    run_fn = compact(extract_function(cloud_src, "void CloudClient::Run("))

    start_ok = bool(start_fn) and "m_thread.joinable()" in start_fn
    rv_clear = stop_fn.find("m_server->SetRendezvousHandler({});")
    join_pos = stop_fn.find("m_thread.join();")
    stop_ok = rv_clear >= 0 and join_pos > rv_clear

    def auth_write_ok(fn: str) -> bool:
        acc = re.search(r'StrField\([A-Za-z_]\w*,"accessToken"\)\.empty\(\)', fn)
        ref = re.search(r'StrField\([A-Za-z_]\w*,"refreshToken"\)\.empty\(\)', fn)
        lock = fn.find("(m_refreshMutex);")
        store = fn.find("StoreTokens(")
        return bool(acc and ref) and lock >= 0 and store > lock and acc.start() < store and ref.start() < store

    refresh_acc = re.search(r'StrField\([A-Za-z_]\w*,"accessToken"\)\.empty\(\)', refresh_fn)
    refresh_store = refresh_fn.find("StoreTokens(")
    refresh_ok = bool(refresh_acc) and refresh_store > refresh_acc.start()

    signout_ok = (
        "m_accessToken.clear();" in signout_fn
        and "m_accessExpiresNs=0;" in signout_fn
        and "m_lastError.clear();" in signout_fn
        and "m_registered=false;" in signout_fn
        and "m_registeredName.clear();" in signout_fn
        and "m_cv.notify_all();" in signout_fn
    )

    wait_calls = list(re.finditer(r"m_cv\.wait_for\(", run_fn))
    # A wait must be stop-responsive one of two equivalent ways: an explicit !m_running predicate,
    # or the loop's `if (!m_running) break;` inside the same lock scope ahead of it (Stop() flips
    # m_running under m_mutex and notifies, so that break - latched while the lock is held - cannot
    # be skipped past, and a wait entered afterwards wakes on that notify_all). R33 rewrote Run() to
    # the second shape; the contract follows the invariant, not the spelling. What stays forbidden is
    # a wait with neither, which makes Stop() sit out the full timeout.
    scope_starts = [s.start() for s in re.finditer(r"unique_locklock\(m_mutex\);", run_fn)]
    responsive = 0
    for w in wait_calls:
        end = run_fn.find(";", w.start())
        call = run_fn[w.start():end + 1] if end >= 0 else run_fn[w.start():]
        prior = [s for s in scope_starts if s < w.start()]
        scope = run_fn[prior[-1]:w.start()] if prior else ""
        if "!m_running" in call or "if(!m_running)break;" in scope:
            responsive += 1
    run_ok = len(wait_calls) >= 4 and responsive == len(wait_calls)

    return start_ok and stop_ok and auth_write_ok(signin_fn) and auth_write_ok(reg_fn) and refresh_ok and signout_ok and run_ok


def check_port_mapper_guards(pm_src: str) -> bool:
    # R33: (a) Start catches std::thread failure and resets m_running; (b) MapUpnp rejects
    # 0.0.0.0 (ext.ip == 0) before AddPortMapping; (c) Unmap clears m_status, m_grantedLifetime,
    # and m_lastLogged so Stop() never leaves stale mapping status. Rename-safe.
    start_fn = compact(extract_function(pm_src, "void PortMapper::Start("))
    upnp_fn = compact(extract_function(pm_src, "bool PortMapper::MapUpnp("))
    unmap_fn = compact(extract_function(pm_src, "void PortMapper::Unmap("))
    start_ok = (
        "try{m_thread=std::thread(" in start_fn
        and "catch(...){m_running=false;}" in start_fn
    )
    upnp_ok = (
        "NetAddress::ParseLiteral(" in upnp_fn
        and bool(re.search(r"[A-Za-z_]\w*\.ip==0", upnp_fn))
    )
    unmap_ok = (
        "m_status.clear();" in unmap_fn
        and "m_grantedLifetime=0;" in unmap_fn
        and "m_lastLogged.clear();" in unmap_fn
    )
    return start_ok and upnp_ok and unmap_ok


def check_desktop_stream_round12(desktop_src: str) -> bool:
    run_raw = extract_function(desktop_src, "void DesktopStream::Run()")
    run_fn = compact(run_raw)
    dev_lost_branch = compact(extract_function(run_raw, "if (!device || FAILED(device->GetDeviceRemovedReason())) {"))
    shutdown = dev_lost_branch.find("capture.Shutdown();")
    conv_rst = dev_lost_branch.find("converter=ColorConverter{};", shutdown if shutdown >= 0 else 0)
    ctx_rst = dev_lost_branch.find("ctx.Reset();")
    dev_rst = dev_lost_branch.find("device.Reset();")
    idle = run_fn.find("lastSent+idleInterval-now));")
    cap = run_fn.find("waitNs=std::min<int64_t>(waitNs,33'000'000);", idle if idle >= 0 else 0)
    timeout = run_fn.find("constUINTcaptureTimeoutMs=waitNs>0?UINT((waitNs+999'999)/1'000'000):0u;", cap if cap >= 0 else 0)
    capture = run_fn.find("capture.Capture(captureTimeoutMs);", timeout if timeout >= 0 else 0)
    return (
        bool(dev_lost_branch)
        and 0 <= shutdown < conv_rst < ctx_rst < dev_rst
        and "ec.twoPass=!m_config.cheapEncode;" in run_fn
        and 0 <= idle < cap < timeout < capture
    )


def check_amf_capped_vbr(amf_src: str, encoder_h_src: str) -> bool:
    amf = compact(amf_src)
    init_fn = compact(extract_function(amf_src, "bool Init(ID3D11Device* device, const EncoderConfig& config)"))
    apply_fn = compact(extract_function(amf_src, "void ApplyPendingBitrateLocked()"))
    derive_fn = compact(extract_function(encoder_h_src, "inline AmfRateParams DeriveAmfParams("))
    return (
        "m_cappedVbr=m_config.cappedVbr;" in init_fn
        and "AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR" in amf
        and "AMF_VIDEO_ENCODER_HEVC_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR" in amf
        and "AMF_VIDEO_ENCODER_AV1_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR" in amf
        # Driver-initiated CBR fallback must Terminate, re-apply all props, and retry Init once.
        and "if(res!=AMF_OK&&m_cappedVbr){" in init_fn
        and "m_cappedVbr=false;" in init_fn
        and "m_encoder->Terminate();" in init_fn
        and init_fn.count("applyEncoderProperties();") == 2
        # Dynamic bitrate updates must separate average target from ceiling peak under VBR.
        and "m_cappedVbr?amfRate.peakBps:amfRate.targetBps" in apply_fn
        and "AMF_VIDEO_ENCODER_PEAK_BITRATE,peakBps)" in apply_fn
        and "AMF_VIDEO_ENCODER_HEVC_PEAK_BITRATE,peakBps)" in apply_fn
        and "AMF_VIDEO_ENCODER_AV1_PEAK_BITRATE,peakBps)" in apply_fn
        # Pure rate derivation honors cappedVbr and keeps peakBps as the VBV reference.
        and "c.cappedVbr?" in derive_fn
        and "peakBps" in derive_fn
    )


def check_t24_wiring(app_src: str, session_src: str, desktop_src: str, amf_src: str) -> bool:
    app = compact(app_src)
    sess = compact(session_src)
    desk = compact(desktop_src)
    amf = compact(amf_src)
    # T2.4: capability dict exposes the new per-codec RPI and vendor-fallback states.
    app_caps = (
        '"vendorFallback",m_caps.vendorFallback' in app
        and '"hevcRpi",m_caps.hevcRpi' in app
        and '"av1Rpi",m_caps.av1Rpi' in app
    )
    # T2.4: the secondary codec fallback recomputes RPI eligibility and the slice count for the
    # downgraded codec instead of keeping the builder's per-request-codec values.
    sess_downgrade = (
        "constEncoderCaps&encNow=App::Get().Caps();" in sess
        and "ResolveRpiActive(encNow,caps,cfg.codec)" in sess
        and "cfg.sliceCount=ResolveEffectiveSlices(eff.vrSlicedEncoding,rpiNow,allowMultiSlice," in sess
    )
    # T2.4: desktop metadata FIFO aligns priming/NeedMoreInput inputs with their later outputs;
    # every encoder reset path drains the queue.
    desk_fifo = (
        "std::deque<rc::DesktopFrameMetadata>pendingMeta;" in desk
        and "if(pendingMeta.size()>=kPendingMetaMax)pendingMeta.pop_front();" in desk
        and "pendingMeta.push_back(curMeta);" in desk
        and "pendingMeta.front();" in desk
        and desk.count("pendingMeta.clear();") >= 3
    )
    # T2.4: AMF bitrate property updates surface a failed SetProperty instead of ignoring it.
    amf_bitrate = (
        "AMF_RESULTres=AMF_OK;" in amf
        and "AMF:bitratepropertyupdatefailed" in amf
    )
    return app_caps and sess_downgrade and desk_fifo and amf_bitrate


def check_mic_player_header_round12(audio_h_src: str) -> bool:
    cls = compact(extract_function(audio_h_src, "class MicPlayer"))
    return "#include<mutex>" in compact(audio_h_src) and "std::mutexm_pushMutex;" in cls


def check_mic_player_round12(audio_src: str) -> bool:
    start_fn = compact(extract_function(audio_src, "bool MicPlayer::Start("))
    stop_fn = compact(extract_function(audio_src, "void MicPlayer::Stop()"))
    push_fn = compact(extract_function(audio_src, "void MicPlayer::PushPacket("))
    red_fn = compact(extract_function(audio_src, "void MicPlayer::PushRedundancy("))
    s_lock = start_fn.find("std::lock_guardlock(m_pushMutex);")
    s_init = start_fn.find("m_decoder.Init(", s_lock if s_lock >= 0 else 0)
    s_run = start_fn.find("m_running=true;}", s_init if s_init >= 0 else 0)
    s_thr = start_fn.find(
        "try{m_thread=std::thread([this]{Run();});}catch(...){std::lock_guardlock(m_pushMutex);m_running=false;returnfalse;}",
        s_run if s_run >= 0 else 0,
    )
    stop_blk = stop_fn.find("{std::lock_guardlock(m_pushMutex);m_running=false;}")
    stop_join = stop_fn.find("if(m_thread.joinable())m_thread.join();", stop_blk if stop_blk >= 0 else 0)
    return (
        0 <= s_lock < s_init < s_run < s_thr
        and 0 <= stop_blk < stop_join
        and "if(!payload||size<=sizeof(rc::AudioPacketHeader))return;std::lock_guardlock(m_pushMutex);if(!m_running)return;" in push_fn
        and "if(!payload||size<=sizeof(rc::AudioPacketHeader))return;std::lock_guardlock(m_pushMutex);if(!m_running||!m_redundancyEnabled)return;" in red_fn
    )


def check_stream_server_round12(server_src: str) -> bool:
    fn = compact(extract_function(server_src, "void StreamServer::HandleHello("))
    pub = fn.find("m_session=session;")
    post = fn.find("ScheduleTeardown(", pub if pub >= 0 else 0)
    unlock = fn.find("lock.unlock();", pub if pub >= 0 else 0)
    send = fn.find("m_socket.SendTo(from,welcomeBytes.data(),welcomeBytes.size());", pub if pub >= 0 else 0)
    return 0 <= pub < post < unlock < send


def check_service_stop_event_round12(service_src: str) -> bool:
    fn = compact(extract_function(service_src, "HANDLE CreateUserStreamerStopEvent("))
    create = fn.find("HANDLEev=CreateEventW(&sa,TRUE,FALSE,kStreamerStopEventName);")
    reset = fn.find("if(ev)ResetEvent(ev);", create if create >= 0 else 0)
    ret = fn.find("returnev;", reset if reset >= 0 else 0)
    return 0 <= create < reset < ret


def check_input_pipe_server_round12(input_pipe_src: str) -> bool:
    fn = compact(extract_function(input_pipe_src, "void RunInputPipeServer("))
    verify = fn.find("if(hooks.verifyPeer&&hooks.verifyPeer(pipe,expectedStreamer,requireSignature,nullptr)&&!stop.load(std::memory_order_acquire)){")
    hs = fn.find("IpcHandshakehs{};", verify if verify >= 0 else 0)
    disc = fn.find("DisconnectNamedPipe(pipe);", hs if hs >= 0 else 0)
    no_flush = "FlushFileBuffers(pipe)" not in fn
    return 0 <= verify < hs < disc and no_flush


def check_desktop_capture_destructor_shutdown(capture_src: str) -> bool:
    return "~DesktopCapture(){Shutdown();}" in compact(capture_src)


def check_capture_host_main_round12(capture_main_src: str) -> bool:
    vid = compact(extract_function(capture_main_src, "void HandleVideoClient("))
    main_fn = compact(extract_function(capture_main_src, "int wmain("))
    cap = vid.find("capture.Capture(waitMs);")
    vstop = vid.find("if(g_stop.load(std::memory_order_acquire))break;", cap if cap >= 0 else 0)
    vwrite = vid.find("if(!WriteExact(pipe,&reply,sizeof(reply)))break;", vstop if vstop >= 0 else 0)
    verify = main_fn.find("if(!VerifyPeerProcess(vpipe,expectedStreamer,requireSignature,&clientPid)){")
    astop = main_fn.find("if(g_stop.load(std::memory_order_acquire)){DisconnectNamedPipe(vpipe);CloseHandle(vpipe);break;}", verify if verify >= 0 else 0)
    auth = main_fn.find("rcs::ipc::VideoAuthReqauthReq{};", astop if astop >= 0 else 0)
    return 0 <= cap < vstop < vwrite and 0 <= verify < astop < auth


def check_service_autostart_not_delayed(service_src: str) -> bool:
    fn = extract_function(service_src, "int InstallService()")
    if not fn:
        return False
    c = compact(fn)
    return (
        "GetLastError()==ERROR_SERVICE_DOES_NOT_EXIST" in c
        and "delayed.fDelayedAutostart=FALSE;" in c
        and "ChangeServiceConfig2W(svc,SERVICE_CONFIG_DELAYED_AUTO_START_INFO,&delayed)!=FALSE" in c
        and "returnok?0:1;" in c
    )


def check_osc_eye_receiver_contracts(osc_src: str) -> bool:
    open_fn = extract_function(osc_src, "bool OpenListenFixedSocket(")
    sub_fn = extract_function(osc_src, "bool SendSubscribePacket(")
    cal_fn = extract_function(osc_src, "void OscEyeReceiver::UpdateCalibration(")
    worker_fn = extract_function(osc_src, "void OscEyeReceiver::WorkerLoop(")
    if not (open_fn and sub_fn and cal_fn and worker_fn):
        return False
    co, cs, cc, cw = compact(open_fn), compact(sub_fn), compact(cal_fn), compact(worker_fn)
    return (
        "if(cfg.port==0){outErr=WSAEINVAL;returnfalse;}" in co
        and "inet_pton(AF_INET,cfg.bindAddress.c_str(),&local.sin_addr)!=1){closesocket(sock);outErr=WSAEINVAL;returnfalse;}" in co
        and "if(rt.cfg.mode!=OscTransportMode::Subscribe)returnfalse;" in cs
        and "m_calSeq.store(seq+2u,std::memory_order_release);" in cc
        and "trackedGaze&&!m_sessionActive.load(std::memory_order_acquire))continue;" in cw
    )


def check_dll_search_hardening(nvenc_src: str, amf_src: str, main_src: str) -> bool:
    # r34 RI-08: vendor encoder DLLs must be loaded with LoadLibraryExW restricted to
    # System32; the bare LoadLibraryW call (search-path hijack surface) must be gone, and
    # the streamer entry must pin the process-wide search before any third-party load.
    for src in (nvenc_src, amf_src):
        if "LoadLibraryW(" in src:
            return False
        if "LoadLibraryExW(" not in src or "LOAD_LIBRARY_SEARCH_SYSTEM32" not in src:
            return False
    return "SetDefaultDllDirectories(" in main_src and "LOAD_LIBRARY_SEARCH_SYSTEM32" in main_src


def main() -> int:
    app_src = APP.read_text(encoding="utf-8")
    server_src = STREAM_SERVER.read_text(encoding="utf-8")
    session_src = CLIENT_SESSION.read_text(encoding="utf-8")
    sender_src = VIDEO_SENDER.read_text(encoding="utf-8")
    vr_src = VR_STREAM.read_text(encoding="utf-8")
    vr_h_src = VR_STREAM.with_name("vr_stream.h").read_text(encoding="utf-8")
    timer_h_src = resolve_repo_file("pc/common/high_res_timer.h").read_text(encoding="utf-8")
    motion_h_src = resolve_repo_file("shared/include/rc/motion_field.h").read_text(encoding="utf-8")
    fovea_h_src = resolve_repo_file("shared/include/rc/fovea_placement.h").read_text(encoding="utf-8")
    desktop_src = DESKTOP_STREAM.read_text(encoding="utf-8")
    nvenc_src = NVENC.read_text(encoding="utf-8")
    encoder_h_src = ENCODER_H.read_text(encoding="utf-8")
    encoder_cpp_src = ENCODER_CPP.read_text(encoding="utf-8")
    amf_src = AMF.read_text(encoding="utf-8")
    mf_src = MF.read_text(encoding="utf-8")
    foveator_src = FOVEATOR.read_text(encoding="utf-8")
    color_convert_src = COLOR_CONVERT.read_text(encoding="utf-8")
    capture_src = DESKTOP_CAPTURE.read_text(encoding="utf-8")
    capture_h_src = DESKTOP_CAPTURE_H.read_text(encoding="utf-8")
    remote_capture_src = REMOTE_DESKTOP_CAPTURE.read_text(encoding="utf-8")
    remote_h_src = REMOTE_DESKTOP_CAPTURE_H.read_text(encoding="utf-8")
    audio_src = AUDIO.read_text(encoding="utf-8")
    ime_src = IME_STATE.read_text(encoding="utf-8")
    driver_src = DRIVER.read_text(encoding="utf-8")
    bridge_host_src = BRIDGE_HOST.read_text(encoding="utf-8")
    transport_src = VIDEO_TRANSPORT.read_text(encoding="utf-8")
    setup_src = SETUP.read_text(encoding="utf-8")
    config_src = STREAM_CONFIG.read_text(encoding="utf-8")
    http_src = HTTP.read_text(encoding="utf-8")
    fw_src = FIREWALL.read_text(encoding="utf-8")
    cloud_src = CLOUD_CLIENT.read_text(encoding="utf-8")
    pm_src = PORT_MAPPER.read_text(encoding="utf-8")
    audio_h_src = AUDIO_H.read_text(encoding="utf-8")
    service_src = SERVICE_MAIN.read_text(encoding="utf-8")
    capture_main_src = CAPTURE_HOST_MAIN.read_text(encoding="utf-8")
    input_pipe_src = INPUT_PIPE_SERVER.read_text(encoding="utf-8")
    hmd_app_src = HEADSET_APP_MAIN.read_text(encoding="utf-8")
    xr_input_src = HEADSET_XR_INPUT.read_text(encoding="utf-8")
    hmd_file_log_src = HEADSET_FILE_LOG.read_text(encoding="utf-8")
    stream_client_src = STREAM_CLIENT_HMD.read_text(encoding="utf-8")
    osc_src = OSC_EYE_RECEIVER.read_text(encoding="utf-8")
    streamer_main_src = STREAMER_MAIN.read_text(encoding="utf-8")

    checks = [
        ("app_shutdown_order", check_app_shutdown_order(app_src)),
        ("stream_server_handle_hello", check_stream_server_handle_hello(server_src)),
        ("client_session_desktop_guards", check_client_session_desktop_guards(session_src)),
        ("client_session_vr_decode_hold_reset", check_client_session_vr_decode_hold_reset(session_src)),
        ("tracking_sample_order", check_tracking_sample_order(session_src)),
        ("hand_haptic_routing", check_hand_haptic_routing(driver_src)),
        ("released_controller_clears_local_ray",
         check_released_controller_clears_local_ray(xr_input_src, hmd_app_src)),
        ("video_sender_guards", check_video_sender_guards(sender_src)),
        ("video_sender_boundary_debt_log", check_video_sender_boundary_debt_log(sender_src)),
        ("video_sender_loss_brake_log", check_video_sender_loss_brake_log(sender_src)),
        ("vr_stream_run_guards", check_vr_stream_run_guards(vr_src)),
        ("vr_stream_diag_ages", check_vr_stream_diag_ages(vr_src)),
        ("vr_stream_boundary_debt_and_flush_order", check_vr_stream_boundary_debt_and_flush_order(vr_src)),
        ("vr_stream_live_fps_1s", check_vr_stream_live_fps_1s(vr_src)),
        ("desktop_stream_guards", check_desktop_stream_guards(desktop_src)),
        ("nvenc_guards", check_nvenc_guards(nvenc_src)),
        ("amf_probe_guards", check_amf_probe_guards(amf_src)),
        ("mf_encoder_guards", check_mf_encoder_guards(mf_src)),
        ("foveator_hdr_guards", check_foveator_hdr_guards(foveator_src)),
        ("color_converter_cache_release", check_color_converter_cache_release(color_convert_src)),
        ("motion_wait_pacing_and_a3_a4_batch",
         check_motion_wait_and_pacing_batch(vr_src, vr_h_src, color_convert_src, desktop_src,
                                            driver_src, timer_h_src, motion_h_src, fovea_h_src)),
        ("foveator_cache_release", check_foveator_cache_release(foveator_src)),
        ("desktop_capture_shutdown", check_desktop_capture_shutdown(capture_src)),
        ("remote_desktop_capture_cancel_guard", check_remote_desktop_capture_cancel_guard(remote_capture_src)),
        ("desktop_stream_quiet_nonblocking", check_desktop_stream_quiet_nonblocking(desktop_src, remote_capture_src, remote_h_src)),
        ("remote_desktop_capture_r33_rework", check_remote_desktop_capture_r33_rework(remote_capture_src, remote_h_src, desktop_src)),
        ("pc_audio_guards", check_pc_audio_guards(audio_src)),
        ("pc_audio_level_meters", check_pc_audio_level_meters(audio_src)),
        ("app_audio_meter", check_app_audio_meter(app_src)),
        ("pc_ime_state", check_pc_ime_state(ime_src)),
        ("session_ime_watch", check_session_ime_watch(session_src)),
        ("driver_flush_order", check_driver_flush_order(driver_src)),
        ("driver_hand_render_model", check_driver_hand_render_model(driver_src)),
        ("driver_steamvr_blackscreen_guards", check_driver_steamvr_blackscreen_guards(driver_src)),
        ("client_session_vr_state_resync", check_client_session_vr_state_resync(session_src)),
        ("bridge_liveness_writers", check_bridge_liveness_writers(bridge_host_src)),
        ("video_transport_burst_spread", check_video_transport_burst_spread(transport_src)),
        ("video_transport_boundary_debt", check_video_transport_boundary_debt(transport_src)),
        ("setup_message_loop", check_setup_message_loop(setup_src)),
        ("setup_button_and_close_paths", check_setup_button_and_close_paths(setup_src)),
        ("setup_cli_pack_extract", check_setup_cli_pack_extract(setup_src)),
        ("stream_server_round10", check_stream_server_round10(server_src)),
        ("video_sender_round10", check_video_sender_round10(sender_src)),
        ("client_session_round10", check_client_session_round10(session_src)),
        ("nvenc_round10", check_nvenc_round10(nvenc_src)),
        ("mf_encoder_round10", check_mf_round10(mf_src)),
        ("amf_encoder_round10", check_amf_round10(amf_src)),
        ("stream_config_round10", check_stream_config_round10(config_src)),
        ("vr_stream_meta_fifo", check_vr_stream_meta_fifo(vr_src)),
        ("client_session_round101", check_client_session_round101(session_src)),
        ("client_session_eye_gaze_arbitration", check_client_session_eye_gaze_arbitration(session_src)),
        ("resolution_budget_session", check_resolution_budget_session(session_src)),
        ("resolution_budget_config", check_resolution_budget_config(config_src)),
        ("p1_encoder_config", check_p1_encoder_config(encoder_h_src, encoder_cpp_src, nvenc_src, config_src, mf_src, amf_src)),
        ("log_verbosity_wiring_session", check_log_verbosity_wiring_session(session_src)),
        ("log_verbosity_wiring_app", check_log_verbosity_wiring_app(app_src)),
        ("log_verbosity_wiring_headset", check_log_verbosity_wiring_headset(hmd_app_src)),
        ("log_verbosity_wiring_filelog", check_log_verbosity_wiring_filelog(hmd_file_log_src)),
        ("log_telemetry_demotions", check_log_telemetry_demotions(sender_src, vr_src, hmd_app_src, stream_client_src)),
        ("http_guards", check_http_guards(http_src)),
        ("firewall_guards", check_firewall_guards(fw_src)),
        ("cloud_client_guards", check_cloud_client_guards(cloud_src)),
        ("port_mapper_guards", check_port_mapper_guards(pm_src)),
        ("desktop_stream_round12", check_desktop_stream_round12(desktop_src)),
        ("t24_encoder_wiring", check_t24_wiring(app_src, session_src, desktop_src, amf_src)),
        ("amf_capped_vbr_rs05", check_amf_capped_vbr(amf_src, encoder_h_src)),
        ("mic_player_header_round12", check_mic_player_header_round12(audio_h_src)),
        ("mic_player_round12", check_mic_player_round12(audio_src)),
        ("stream_server_round12", check_stream_server_round12(server_src)),
        ("service_stop_event_round12", check_service_stop_event_round12(service_src)),
        ("input_pipe_server_round12", check_input_pipe_server_round12(input_pipe_src)),
        ("capture_host_main_round12", check_capture_host_main_round12(capture_main_src)),
        ("desktop_capture_destructor_shutdown", check_desktop_capture_destructor_shutdown(capture_h_src)),
        ("service_autostart_not_delayed", check_service_autostart_not_delayed(service_src)),
        ("osc_eye_receiver_contracts", check_osc_eye_receiver_contracts(osc_src)),
        ("dll_search_hardening", check_dll_search_hardening(nvenc_src, amf_src, streamer_main_src)),
    ]
    for name, ok in checks:
        if not ok:
            print(f"FAIL: PC runtime contract '{name}' failed")
            return 1

    # Negative-mutation self-tests proving every check catches a reverted fix.
    mwb_sources = [vr_src, vr_h_src, color_convert_src, desktop_src, driver_src, timer_h_src, motion_h_src, fovea_h_src]

    def mwb(i: int):
        return lambda mutated: check_motion_wait_and_pacing_batch(*(
            mwb_sources[:i] + [mutated] + mwb_sources[i + 1:]
        ))

    mutations = [
        ("app_shutdown:swap_order",
         app_src.replace("m_server.Stop();\n    m_bridge.SetSkipSharedReleaseOnStop(RetirePool::Global().Live() != 0);\n    m_bridge.Stop();",
                        "m_bridge.Stop();\n    m_server.Stop();", 1),
         app_src, check_app_shutdown_order),
        ("app_audio_meter:run_without_stream",
         app_src.replace("m_audioMeterWanted && m_streaming.load(std::memory_order_relaxed) && !ShuttingDown()",
                         "m_audioMeterWanted && !ShuttingDown()", 1),
         app_src, check_app_audio_meter),
        ("app_audio_meter:stop_waits_on_thread",
         app_src.replace("    if (!run) {\n        m_audioMeterStop.store(true, std::memory_order_relaxed);\n        return;\n    }",
                         "    if (!run) {\n        m_audioMeterStop.store(true, std::memory_order_relaxed);\n        if (m_audioMeterThread.joinable()) m_audioMeterThread.join();\n        return;\n    }", 1),
         app_src, check_app_audio_meter),
        ("app_audio_meter:measuring_stays_on",
         app_src.replace("    audio::SetLevelMetersEnabled(false);\n    audio::ResetLevelMeters();\n", "", 1),
         app_src, check_app_audio_meter),
        ("app_audio_meter:session_start_skips_meter",
         app_src.replace("void App::OnSessionStarted(ClientSession* session) {\n    m_streaming = true;\n    UpdateAudioMeter();",
                         "void App::OnSessionStarted(ClientSession* session) {\n    m_streaming = true;", 1),
         app_src, check_app_audio_meter),
        ("app_audio_meter:session_end_skips_meter",
         app_src.replace("void App::OnSessionEnded(ClientSession* session, const std::string& reason) {\n    m_streaming = false;\n    UpdateAudioMeter();",
                         "void App::OnSessionEnded(ClientSession* session, const std::string& reason) {\n    m_streaming = false;", 1),
         app_src, check_app_audio_meter),
        ("app_audio_meter:shutdown_leaks_thread",
         app_src.replace("m_audioMeterStop.store(true, std::memory_order_relaxed);\n        if (m_audioMeterThread.joinable()) m_audioMeterThread.join();\n    }\n    {\n        std::lock_guard lock(m_uiMutex);",
                         "m_audioMeterStop.store(true, std::memory_order_relaxed);\n    }\n    {\n        std::lock_guard lock(m_uiMutex);", 1),
         app_src, check_app_audio_meter),
        ("app_audio_meter:ui_message_ignored",
         app_src.replace('} else if (type == "setAudioMeter") {', '} else if (type == "setAudioMeterX") {', 1),
         app_src, check_app_audio_meter),
        ("pc_audio_level_meters:loopback_measures_when_off",
         audio_src.replace("if (metersOn) g_speakerPeak.Push(framePeak);", "g_speakerPeak.Push(framePeak);", 1),
         audio_src, check_pc_audio_level_meters),
        ("pc_audio_level_meters:mic_measures_when_off",
         audio_src.replace("if (metersOn) meterPeak = std::max(meterPeak, std::fabs(v));",
                           "meterPeak = std::max(meterPeak, std::fabs(v));", 1),
         audio_src, check_pc_audio_level_meters),
        ("pc_audio_level_meters:mic_ignores_switch",
         audio_src.replace("level.Update();\n            const bool metersOn = g_levelMetersEnabled.load(std::memory_order_relaxed);",
                           "level.Update();\n            const bool metersOn = true;", 1),
         audio_src, check_pc_audio_level_meters),
        ("pc_audio_level_meters:mic_measured_before_limiter",
         audio_src.replace("const float v = rc::SoftLimitSample(rawV, 0.90f);\n                if (metersOn) meterPeak = std::max(meterPeak, std::fabs(v));",
                           "if (metersOn) meterPeak = std::max(meterPeak, std::fabs(rawV));\n                const float v = rc::SoftLimitSample(rawV, 0.90f);", 1),
         audio_src, check_pc_audio_level_meters),
        ("pc_ime_state:refused_window_reads_as_letters",
         ime_src.replace("return finish(ClassifyIme(langId, asked != 0, int(answer)));",
                         "return finish(ClassifyIme(langId, true, int(answer)));", 1),
         ime_src, check_pc_ime_state),
        ("pc_ime_state:report_every_reading",
         ime_src.replace("if (news) {", "if (true) {", 1),
         ime_src, check_pc_ime_state),
        ("pc_ime_state:refused_reading_is_news",
         ime_src.replace("const bool news = state.mode != ImeMode::Unknown && (!heard || !(state == last));",
                         "const bool news = !heard || !(state == last);", 1),
         ime_src, check_pc_ime_state),
        ("pc_ime_state:stop_leaves_thread",
         ime_src.replace("    if (m_thread.joinable() && m_thread.get_id() != std::this_thread::get_id()) m_thread.join();\n    if (wasRunning)",
                         "    if (wasRunning)", 1),
         ime_src, check_pc_ime_state),
        ("session_ime_watch:watch_without_input_permission",
         session_src.replace("if (m_inputAllowed.load()) StartImeWatch();", "StartImeWatch();", 1),
         session_src, check_session_ime_watch),
        ("session_ime_watch:switch_allowed_without_input_permission",
         session_src.replace("type == rc::msg::kKey || type == rc::msg::kText || type == rc::msg::kPcKeyboard ||\n                         type == rc::msg::kImeToggle;",
                             "type == rc::msg::kKey || type == rc::msg::kText;", 1),
         session_src, check_session_ime_watch),
        ("session_ime_watch:closed_session_injects",
         session_src.replace("        if (m_closed.load(std::memory_order_acquire)) return;\n", "", 1),
         session_src, check_session_ime_watch),
        ("session_ime_watch:close_keeps_watcher",
         session_src.replace("    StopImeWatch();\n    if (!firstClose) {", "    if (!firstClose) {", 1),
         session_src, check_session_ime_watch),
        ("session_ime_watch:close_stops_after_teardown",
         session_src.replace("    StopImeWatch();\n    if (!firstClose) {", "    if (!firstClose) {", 1)
         .replace("m_connection->SendDisconnect();",
                  "m_connection->SendDisconnect();\n        StopImeWatch();", 1),
         session_src, check_session_ime_watch),
        ("session_ime_watch:switch_request_dropped",
         session_src.replace("        if (type == rc::msg::kImeToggle) {\n            input::ToggleForegroundIme();\n            return;\n        }\n", "", 1),
         session_src, check_session_ime_watch),
        ("stream_server:publish_before_teardown",
         server_src.replace('previous->Close("replaced");', "", 1),
         server_src, check_stream_server_handle_hello),
        ("stream_server:drop_running_guard",
         server_src.replace("if (!m_running) {", "if (m_running) {", 1),
         server_src, check_stream_server_handle_hello),
        ("stream_server:publish_after_post",
         server_src.replace("    m_session = session;\n", "", 1),
         server_src, check_stream_server_handle_hello),
        ("stream_server:unconditional_end_report",
         server_src.replace('if (previous && !live && !ActiveSession()) App::Get().OnSessionEnded(previous.get(), "replaced");',
                            'if (previous) App::Get().OnSessionEnded(previous.get(), "replaced");', 1),
         server_src, check_stream_server_handle_hello),
        ("stream_server:close_without_mark_replaced",
         server_src.replace("previous->MarkReplaced();", "", 1),
         server_src, check_stream_server_handle_hello),
        ("client_session:drop_release_all",
         session_src.replace("RC_LOGI(\"Desktop: stopped %zu monitor stream(s)\", old.size());\n        {\n            std::lock_guard inputLock(m_inputMutex);\n            input::ReleaseAll();\n        }",
                             "RC_LOGI(\"Desktop: stopped %zu monitor stream(s)\", old.size());", 1),
         session_src, check_client_session_desktop_guards),
        ("client_session:drop_per_adapter_caps",
         session_src.replace("capsForAdapter(mon->adapterLuid)", "App::Get().Caps()", 1),
         session_src, check_client_session_desktop_guards),
        ("client_session:drop_resolve_codec",
         session_src.replace("ResolveCodecForCaps(cfg.codec, cfg.tenBit, monCaps, caps.hevc, caps.av1)",
                             "ResolvedCodec{cfg.codec, cfg.tenBit, false}", 1),
         session_src, check_client_session_desktop_guards),
        ("client_session:stop_vr_drops_decode_bound_reset",
         session_src.replace("old.swap(m_vr);\n        m_decodeBoundSinceNs = 0;", "old.swap(m_vr);", 1),
         session_src, check_client_session_vr_decode_hold_reset),
        ("client_session:stop_vr_drops_decode_hold_reset",
         session_src.replace("m_decodeBoundSinceNs = 0;\n        m_decodeProfileHoldUntilNs = 0;",
                             "m_decodeBoundSinceNs = 0;", 1),
         session_src, check_client_session_vr_decode_hold_reset),
        ("video_sender:drop_guard_mutex_setprofile",
         sender_src.replace("std::lock_guard lock(m_guardMutex);\n    m_profile = profile;",
                            "m_profile = profile;", 1),
         sender_src, check_video_sender_guards),
        ("video_sender:drop_guard_mutex_startat",
         sender_src.replace("std::lock_guard lock(m_guardMutex);\n    m_guard.SeedCeiling(",
                            "m_guard.SeedCeiling(", 1),
         sender_src, check_video_sender_guards),
        ("video_sender:drop_guard_mutex_send",
         sender_src.replace("std::lock_guard guardLock(m_guardMutex);\n                cfg = m_guard.Config();",
                            "cfg = m_guard.Config();", 1),
         sender_src, check_video_sender_guards),
        ("video_sender:drop_guard_mutex_onfeedback",
         sender_src.replace("std::lock_guard guardLock(m_guardMutex);\n        // Read the ceiling under the same lock SetMaxBitrate writes it with, then step the\n        // brake and guard from that snapshot: a concurrent SetMaxBitrate reset can no longer\n        // be overwritten by a tick computed from the previous ceiling.\n        aim = m_adaptive ? m_maxKbps.load(std::memory_order_relaxed) : m_targetKbps.load(std::memory_order_relaxed);",
                            "// Read the ceiling under the same lock SetMaxBitrate writes it with, then step the\n        // brake and guard from that snapshot: a concurrent SetMaxBitrate reset can no longer\n        // be overwritten by a tick computed from the previous ceiling.\n        aim = m_adaptive ? m_maxKbps.load(std::memory_order_relaxed) : m_targetKbps.load(std::memory_order_relaxed);", 1),
         sender_src, check_video_sender_guards),
        ("video_sender:aim_loaded_outside_guard_lock",
         sender_src.replace("std::lock_guard guardLock(m_guardMutex);\n        // Read the ceiling under the same lock SetMaxBitrate writes it with, then step the\n        // brake and guard from that snapshot: a concurrent SetMaxBitrate reset can no longer\n        // be overwritten by a tick computed from the previous ceiling.\n        aim = m_adaptive ? m_maxKbps.load(std::memory_order_relaxed) : m_targetKbps.load(std::memory_order_relaxed);",
                            "aim = m_adaptive ? m_maxKbps.load(std::memory_order_relaxed) : m_targetKbps.load(std::memory_order_relaxed);\n        std::lock_guard guardLock(m_guardMutex);", 1),
         sender_src, check_video_sender_guards),
        ("video_sender:drop_pace_wire_rate",
         sender_src.replace("PaceWireRateKbps(paceBase, CurrentFecPercent(), measuredOverhead)", "paceBase", 1),
         sender_src, check_video_sender_guards),
        ("video_sender:drop_fec_frames_lost_trigger",
         sender_src.replace("(measured || total > 0 || fb.framesLost > 0)", "(measured || total > 0)", 1),
         sender_src, check_video_sender_guards),
        ("vr_stream:drop_flush_before_motion",
         vr_src.replace("if (converted && motionReady && !skipMotionForPressure && !skipMotionForIdle && !skipMotionForStride) {\n            // Hand the GPU the YUV conversion first so NVENC/AMF/MFT can start right after\n            // job handoff instead of waiting behind the 6 motion-estimation compute passes.\n            ctx->Flush();",
                        "if (converted && motionReady && !skipMotionForPressure && !skipMotionForIdle && !skipMotionForStride) {", 1),
         vr_src, check_vr_stream_run_guards),
        ("vr_stream:drop_device_shared_guard",
         vr_src.replace("if (!device || !shared) {", "if (false) {", 1),
         vr_src, check_vr_stream_run_guards),
        ("desktop_stream:pace_before_wants_frame",
         desktop_src.replace("if (!wanted && t - lastSent < interval) continue;",
                             "if (t - lastSent < interval) continue;", 1),
         desktop_src, check_desktop_stream_guards),
        ("desktop_stream:drop_align_even",
         desktop_src.replace("AlignEvenDimension(m_config.width)", "m_config.width", 1),
         desktop_src, check_desktop_stream_guards),
        ("desktop_stream:drop_error_device_removed_check",
         desktop_src.replace("result == DesktopCapture::Result::Lost || result == DesktopCapture::Result::Error",
                             "result == DesktopCapture::Result::Lost", 1),
         desktop_src, check_desktop_stream_guards),
        ("nvenc:ref_inval_ignores_useSlices",
         nvenc_src.replace("m_config.codec, useSlices,", "m_config.codec, m_config.sliceCount > 1,", 1),
         nvenc_src, check_nvenc_guards),
        ("nvenc:drop_qpmap_clear_zero_delta",
         nvenc_src.replace("if (centerDelta == 0 && edgeDelta == 0) {\n            m_qpMap.clear();\n            return;\n        }", "", 1),
         nvenc_src, check_nvenc_guards),
        ("amf_probe:drop_accel_not_supported",
         amf_src.replace("compCaps->GetAccelerationType() != amf::AMF_ACCEL_NOT_SUPPORTED;", "true;", 1),
         amf_src, check_amf_probe_guards),
        ("amf_probe:drop_terminate",
         amf_src.replace("c->Terminate();", "", 1),
         amf_src, check_amf_probe_guards),
        ("mf_encoder:drop_intype_bt709",
         mf_src.replace("ComPtr<IMFMediaType> inType = makeInType(true);",
                        "ComPtr<IMFMediaType> inType = makeInType(false);", 1),
         mf_src, check_mf_encoder_guards),
        ("mf_encoder:drop_switch_to_thread",
         mf_src.replace("SwitchToThread();", "rc::SleepMs(1);", 1),
         mf_src, check_mf_encoder_guards),
        ("foveator:drop_hdr_to_sdr",
         foveator_src.replace("if (layout.w > 0.5) res.rgb = ToSdrSrgb(res.rgb);", "", 1),
         foveator_src, check_foveator_hdr_guards),
        ("color_convert:drop_dtor_cache_release",
         color_convert_src.replace("ColorConverter::~ColorConverter() {\n    // The SRV cache lives on the YUV texture and holds views of the last inputs.\n    // Releasing those views only from the texture destructor leaves the NVIDIA\n    // driver threads that Convert started alive after the D3D device is gone.\n    ResetInputCache();\n    DropSrvCache(m_yuv.Get(), kColorConvertSrvCacheGuid);\n}",
                                   "ColorConverter::~ColorConverter() {}", 1),
         color_convert_src, check_color_converter_cache_release),
        ("foveator:drop_init_cache_release",
         foveator_src.replace("    ReleaseInputCache();\n    m_device = device;\n    m_output.Reset();",
                              "    m_device = device;\n    m_output.Reset();", 1),
         foveator_src, check_foveator_cache_release),
        ("desktop_capture:drop_cursor_reset",
         capture_src.replace("m_cursorColor.Reset();", "", 1),
         capture_src, check_desktop_capture_shutdown),
        ("desktop_capture:drop_ctx_reset",
         capture_src.replace("m_ctx.Reset();", "", 1),
         capture_src, check_desktop_capture_shutdown),
        ("desktop_capture:drop_device_reset",
         capture_src.replace("m_device.Reset();", "", 1),
         capture_src, check_desktop_capture_shutdown),
        ("pc_audio:drop_loopback_start_check",
         audio_src.replace("FAILED(hr = client->Start())", "false", 1),
         audio_src, check_pc_audio_guards),
        ("pc_audio:drop_mic_start_check",
         audio_src.replace("if (FAILED(client->Start())) {", "if (false) {", 1),
         audio_src, check_pc_audio_guards),
        ("pc_audio:skip_padding_on_timeout",
         audio_src.replace(
             "UINT32 padding = 0;\n            if (FAILED(client->GetCurrentPadding(&padding))) break;\n            if (waitRes != WAIT_OBJECT_0) continue;",
             "if (waitRes != WAIT_OBJECT_0) continue;\n            UINT32 padding = 0;\n            if (FAILED(client->GetCurrentPadding(&padding))) break;",
             1,
         ),
         audio_src, check_pc_audio_guards),
        ("pc_audio:drop_localized_iface_match",
         audio_src.replace("NormalizeEndpointToken(ifaceName)", 'L""', 1),
         audio_src, check_pc_audio_guards),
        ("pc_audio:drop_fallback_endpoint",
         audio_src.replace("const ERole roles[] = {eConsole, eMultimedia};", "const ERole roles[] = {};", 1),
         audio_src, check_pc_audio_guards),
        ("video_sender:drop_unsent_rearm",
         sender_src.replace("if (sent == 0) {\n        if (!m_stopping.load(std::memory_order_acquire)) {\n            const bool socketRefused = m_packetizer.SendFailures() != refusedBefore;\n            if (!socketRefused) m_keyframeRequested = true;",
                            "if (sent == 0) {\n        if (false) {\n            const bool socketRefused = true;\n            if (!socketRefused) m_keyframeRequested = false;", 1),
         sender_src, check_video_sender_guards),
        ("video_sender:drop_send_failure_kind",
         sender_src.replace("socketRefused ? SendFailureKind::SocketRefused : SendFailureKind::OversizeOrInvalid",
                            "SendFailureKind::OversizeOrInvalid", 1),
         sender_src, check_video_sender_guards),
        ("video_sender:revert_baseline_dt_norm",
         sender_src.replace("StepQueueBaselineMs(m_queueBaselineMs, q, baselineDtSec)",
                            "(q < m_queueBaselineMs || m_queueBaselineMs < 0) ? q : m_queueBaselineMs + 0.01", 1),
         sender_src, check_video_sender_guards),
        ("video_sender:revert_loss_dt_norm",
         sender_src.replace("UpdateLossAvg(prevLoss, total, fb.fragmentsLost, fb.framesLost, lossDtSec)",
                            "prevLoss * 0.8 + lossRate * 0.2", 1),
         sender_src, check_video_sender_guards),
        ("video_sender:drop_loss_idle_clock",
         sender_src.replace("AdvanceLossClock(m_lossClock, total > 0 || fb.framesLost > 0, now)",
                            "FeedbackDtSec(0, now)", 1),
         sender_src, check_video_sender_guards),
        ("video_sender:drop_guard_mutex_setmaxbitrate",
         sender_src.replace("std::lock_guard lock(m_guardMutex);\n    const uint32_t oldMax = m_maxKbps.exchange(kbps, std::memory_order_relaxed);",
                            "const uint32_t oldMax = m_maxKbps.exchange(kbps, std::memory_order_relaxed);", 1),
         sender_src, check_video_sender_guards),
        ("video_sender:drop_setmaxbitrate_ceiling_reset",
         sender_src.replace("if (m_adaptive && kbps > oldMax) {\n        m_adaptiveCeilingFound = false;\n        rc::QueueGuardConfig cfg = m_guard.Config();\n        ApplyAdaptiveCeilingRiseConfig(cfg, false);\n        m_guard.Configure(cfg);\n    }",
                            "", 1),
         sender_src, check_video_sender_guards),
        ("video_sender:drop_loss_brake_ceiling_coupling",
         sender_src.replace("const bool brakeActive = !brake.released && brake.capKbps > 0;",
                            "const bool brakeActive = false;", 1),
         sender_src, check_video_sender_guards),
        ("video_sender:drop_guard_active_release_gate",
         sender_src.replace("const bool guardActive = res.capKbps > 0;",
                            "const bool guardActive = false;", 1),
         sender_src, check_video_sender_guards),
        ("video_sender:drop_brake_release_ceiling_reset",
         sender_src.replace("NextAdaptiveCeilingFound(m_adaptiveCeilingFound, res.action, guardActive, brakeActive, brake.released)",
                            "NextAdaptiveCeilingFound(m_adaptiveCeilingFound, res.action, guardActive, brakeActive, false)", 1),
         sender_src, check_video_sender_guards),
        ("video_sender:pass_loss_avg_to_guard",
         sender_src.replace("res = m_guard.Update(aim, q, queueFloor, keyframeEpisode, now, lossRate);",
                            "res = m_guard.Update(aim, q, queueFloor, keyframeEpisode, now, lossAvg);", 1),
         sender_src, check_video_sender_guards),
        ("vr_stream:flush_after_release_sync",
         vr_src.replace("ctx->Flush();\n        if (mutex) mutex->ReleaseSync(0);",
                        "if (mutex) mutex->ReleaseSync(0);\n        ctx->Flush();", 1),
         vr_src, check_vr_stream_run_guards),
        ("vr_stream:drop_config_gen_motion_clear",
         vr_src.replace("if (currentConfigGen != lastConfigGen) {\n            lastConfigGen = currentConfigGen;\n            motionViews.clear();\n        }", "", 1),
         vr_src, check_vr_stream_run_guards),
        ("vr_stream:drop_sender_fail_chain_broken",
         vr_src.replace("m_staleFlush.chainBroken = true;", ""),
         vr_src, check_vr_stream_run_guards),
        ("vr_stream:drop_socket_refused_keyframe_backoff",
         vr_src.replace("m_staleFlush.keyframeSuppressUntilNs = failNow + rc::kSocketRefusedBackoffNs;", "", 1),
         vr_src, check_vr_stream_run_guards),
        ("vr_stream:unthrottled_probe_on_socket_refused",
         vr_src.replace("rc::ShouldProbeSocketRefusedKeyframe(send.frame.keyframe || send.recovery, failNow,\n"
                        "                                                         socketRefusedProbeUntilNs)",
                        "true", 1),
         vr_src, check_vr_stream_run_guards),
        ("vr_stream:drop_socket_refused_immediate_probe",
         vr_src.replace("if (rc::ShouldProbeSocketRefusedKeyframe(send.frame.keyframe || send.recovery, failNow,\n"
                        "                                                         socketRefusedProbeUntilNs)) {\n"
                        "                    m_sender.RequestKeyframe();\n"
                        "                }", "", 1),
         vr_src, check_vr_stream_run_guards),
        ("vr_stream:unconditional_keyframe_on_socket_refused",
         vr_src.replace("} else if (fail == SendFailureKind::OversizeOrInvalid) {",
                        "} if (true) {", 1),
         vr_src, check_vr_stream_run_guards),
        ("vr_stream:drop_stopping_send_break",
         vr_src.replace("if (fail == SendFailureKind::Stopping) break;",
                        "if (false) break;", 1),
         vr_src, check_vr_stream_run_guards),
        ("vr_stream:drop_motion_pressure_gate",
         vr_src.replace("if (converted && motionReady && !skipMotionForPressure && !skipMotionForIdle && !skipMotionForStride) {",
                        "if (converted && motionReady) {", 1),
         vr_src, check_vr_stream_run_guards),
        ("vr_stream:drop_gpu_pressure_helper",
         vr_src.replace("ShouldSkipMotionForGpuPressure(", "SkipDisabled(", 1),
         vr_src, check_vr_stream_run_guards),
        ("desktop_stream:drop_oversize_keyframe_notify",
         desktop_src.replace("} else if (fail == SendFailureKind::OversizeOrInvalid && out.keyframe) {\n                encoder->OnOversizeKeyframe();\n            }", "}", 1),
         desktop_src, check_desktop_stream_guards),
        ("desktop_stream:unconditional_oversize_keyframe_notify",
         desktop_src.replace("} else if (fail == SendFailureKind::OversizeOrInvalid && out.keyframe) {",
                             "} if (out.keyframe) {", 1),
         desktop_src, check_desktop_stream_guards),
        ("desktop_stream:drop_socket_refused_chain_broken",
         desktop_src.replace("chainBroken = true;", "", 1),
         desktop_src, check_desktop_stream_guards),
        ("desktop_stream:drop_socket_refused_probe",
         desktop_src.replace("if (rc::ShouldProbeSocketRefusedKeyframe(out.keyframe || recovery, failNow,\n"
                             "                                                         socketRefusedProbeUntilNs)) {\n"
                             "                    m_sender.RequestKeyframe();\n"
                             "                }", "", 1),
         desktop_src, check_desktop_stream_guards),
        ("desktop_stream:drop_socket_refused_backoff",
         desktop_src.replace("keyframeSuppressUntilNs = failNow + rc::kSocketRefusedBackoffNs;", "", 1),
         desktop_src, check_desktop_stream_guards),
        ("nvenc:treat_non_idr_i_as_keyframe",
         nvenc_src.replace("(m_config.codec == rc::VideoCodec::AV1)\n                                           ? isIntra\n                                           : (lock.pictureType == NV_ENC_PIC_TYPE_IDR);",
                           "isIntra;", 1),
         nvenc_src, check_nvenc_guards),
        ("nvenc:drop_idr_qp_boost",
         nvenc_src.replace("if (out.data.size() > 2'600'000u)", "if (false)", 1),
         nvenc_src, check_nvenc_guards),
        # R32 FrameLockGuard shape: the old dstMutex/syncMutex locals are gone, so the old
        # needle would be a stale no-op. Three mutations pin the new structural anchors:
        # release before flush, release detached from flush (metadata writes stretch between),
        # and wrong (sync-first) release order inside the guard.
        ("driver:release_locks_before_flush",
         driver_src.replace("m_ctx->Flush();", "__FLUSH__", 1)
                   .replace("locks.ReleaseLocks();", "m_ctx->Flush();", 1)
                   .replace("__FLUSH__", "locks.ReleaseLocks();", 1),
         driver_src, check_driver_flush_order),
        ("driver:release_locks_after_metadata",
         driver_src.replace("locks.ReleaseLocks();", "MemoryBarrier();\n        locks.ReleaseLocks();", 1),
         driver_src, check_driver_flush_order),
        ("driver:release_sync_before_dst",
         driver_src.replace("void ReleaseLocks() {",
                            "void ReleaseLocks() {\n        if (m_sync) { m_sync->ReleaseSync(0); m_sync.Reset(); return; }",
                            1),
         driver_src, check_driver_flush_order),
        ("driver:hand_render_model_mismatch",
         driver_src.replace('"{rincast}rincast_hand"', '"{rincast}missing_hand_model"', 1),
         driver_src, check_driver_hand_render_model),
        ("driver:standby_always_false",
         driver_src.replace(
             "    bool ShouldBlockStandbyMode() override {\n"
             "        const rcvr::Shared* s = g_shared ? g_shared->bridge.shared() : nullptr;\n"
             "        return s && s->headsetConnected != 0 && g_shared->bridge.StreamerAlive();\n"
             "    }",
             "    bool ShouldBlockStandbyMode() override { return false; }", 1),
         driver_src, check_driver_steamvr_blackscreen_guards),
        ("driver:hmd_enter_standby_empty",
         driver_src.replace('    void EnterStandby() override { Log("HMD entered SteamVR standby"); }',
                            "    void EnterStandby() override {}", 1),
         driver_src, check_driver_steamvr_blackscreen_guards),
        ("driver:provider_standby_empty",
         driver_src.replace(
             '    void EnterStandby() override {\n'
             '        const rcvr::Shared* s = g_shared ? g_shared->bridge.shared() : nullptr;\n'
             '        Log("Provider entered SteamVR standby (headsetConnected=%d, streamerAlive=%d)",\n'
             '            (s && s->headsetConnected != 0) ? 1 : 0, (g_shared && g_shared->bridge.StreamerAlive()) ? 1 : 0);\n'
             '    }',
             "    void EnterStandby() override {}", 1),
         driver_src, check_driver_steamvr_blackscreen_guards),
        ("driver:luid_before_init_graphics",
         driver_src.replace(
             "        InitGraphics();\n"
             "        const LUID activeLuid = (m_actualLuid.LowPart || m_actualLuid.HighPart) ? m_actualLuid : m_cfg.adapterLuid;\n"
             "        const uint64_t luid = (uint64_t(uint32_t(activeLuid.HighPart)) << 32) | activeLuid.LowPart;\n"
             "        if (luid) props->SetUint64Property(c, vr::Prop_GraphicsAdapterLuid_Uint64, luid);",
             "        const uint64_t luid = (uint64_t(uint32_t(m_cfg.adapterLuid.HighPart)) << 32) | m_cfg.adapterLuid.LowPart;\n"
             "        props->SetUint64Property(c, vr::Prop_GraphicsAdapterLuid_Uint64, luid);\n"
             "        InitGraphics();", 1),
         driver_src, check_driver_steamvr_blackscreen_guards),
        ("driver:present_keeps_layers_when_unhealthy",
         driver_src.replace(
             "        if (!GraphicsHealthy()) {\n"
             "            std::lock_guard lock(m_layerMutex);\n"
             "            m_layers.clear();\n"
             "            return;\n"
             "        }",
             "        if (!GraphicsHealthy()) return;", 1),
         driver_src, check_driver_steamvr_blackscreen_guards),
        ("driver:frame_timing_uninitialized",
         driver_src.replace(
             "    void GetFrameTiming(vr::DriverDirectMode_FrameTiming* timing) override {\n"
             "        if (!timing) return;\n"
             "        timing->m_nNumFramePresents = 1;\n"
             "        timing->m_nNumMisPresented = 0;\n"
             "        timing->m_nNumDroppedFrames = 0;\n"
             "        timing->m_nReprojectionFlags = 0;\n"
             "    }",
             "    void GetFrameTiming(vr::DriverDirectMode_FrameTiming* timing) override { timing->m_nReprojectionFlags = 0; }", 1),
         driver_src, check_driver_steamvr_blackscreen_guards),
        ("client_session:start_vr_unpause_drops_keyframe",
         session_src.replace("        vr->SetPaused(false);\n        vr->RequestKeyframe();",
                             "        vr->SetPaused(false);", 1),
         session_src, check_client_session_vr_state_resync),
        ("client_session:start_vr_unpause_drops_running_resync",
         session_src.replace(
             '                SendControl({{"type", rc::msg::kVrState}, {"state", "running"}, {"producer", curProducer}, {"app", curApp}});\n                App::Get().OnVrStateChanged("running", curProducer, curApp);\n            }\n        }\n        return;',
             '            }\n        }\n        return;', 1),
         session_src, check_client_session_vr_state_resync),
        ("client_session:launch_steamvr_running_drops_resync",
         session_src.replace(
             '            stream->RequestKeyframe();\n            SendControl({{"type", rc::msg::kVrState}, {"state", "running"}, {"producer", curProducer}, {"app", curApp}});\n            App::Get().OnVrStateChanged("running", curProducer, curApp);\n            return;',
             '            stream->RequestKeyframe();\n            return;', 1),
         session_src, check_client_session_vr_state_resync),
        ("client_session:launch_steamvr_arm_uses_stale_state",
         session_src.replace(
             "        if (m_vr && m_vr->Running()) arm = false;",
             '        if (m_vrState == "running") arm = false;', 1),
         session_src, check_client_session_vr_state_resync),
        ("client_session:start_vr_drops_headset_connected",
         session_src.replace("    bridge.SetHeadsetConnected(true);\n", "", 1),
         session_src, check_client_session_vr_state_resync),
        ("client_session:close_drops_headset_connected",
         session_src.replace("        App::Get().Bridge().SetHeadsetConnected(false);\n", "", 1),
         session_src, check_client_session_vr_state_resync),
        ("client_session:start_vr_post_close_keeps_headset_bit",
         session_src.replace(
             "    if (m_closed.load(std::memory_order_acquire)) {\n"
             "        // Close() latched while this worker was inside Configure (wedged worker retired past\n"
             "        // Close's wait): a real disconnect has taken the bridge down, and a closed session must\n"
             "        // not keep building or leave headsetConnected stuck at 1.\n"
             "        if (!m_replaced.load(std::memory_order_relaxed)) bridge.SetHeadsetConnected(false);\n"
             "        return;\n"
             "    }\n", "", 1),
         session_src, check_client_session_vr_state_resync),
        ("client_session:tick_resync_drops_app_ui_notify",
         session_src.replace(
             '            SendControl({{"type", rc::msg::kVrState}, {"state", "running"}, {"producer", curProducer}, {"app", curApp}});\n'
             '            App::Get().OnVrStateChanged("running", curProducer, curApp);\n'
             '        }\n', 
             '            SendControl({{"type", rc::msg::kVrState}, {"state", "running"}, {"producer", curProducer}, {"app", curApp}});\n'
             '        }\n', 1),
         session_src, check_client_session_vr_state_resync),
        ("bridge_liveness:heartbeat_stops_refreshing",
         bridge_host_src.replace(
             "            InterlockedExchange64(&m_shared->streamerHeartbeatNs, now);\n", "", 1),
         bridge_host_src, check_bridge_liveness_writers),
        # Space Drag: each WritePlayspace publish site must have its own pin.
        ("bridge_liveness:start_drops_playspace_publish",
         bridge_host_src.replace(
             "        rcvr::WritePlayspace(shared, m_playspace);\n", "", 1),
         bridge_host_src, check_bridge_liveness_writers),
        ("bridge_liveness:stop_drops_playspace_publish",
         bridge_host_src.replace(
             "        m_playspace = {};\n"
             "        if (m_shared) rcvr::WritePlayspace(m_shared, m_playspace);\n",
             "        m_playspace = {};\n", 1),
         bridge_host_src, check_bridge_liveness_writers),
        ("bridge_liveness:heartbeat_drops_playspace_refresh",
         bridge_host_src.replace(
             "            rcvr::WritePlayspace(m_shared, psCopy);\n", "", 1),
         bridge_host_src, check_bridge_liveness_writers),
        ("bridge_liveness:reset_drops_playspace_publish",
         bridge_host_src.replace(
             "    m_playspace = {};\n"
             "    if (m_shared) rcvr::WritePlayspace(m_shared, m_playspace);\n",
             "    m_playspace = {};\n", 1),
         bridge_host_src, check_bridge_liveness_writers),
        ("bridge_liveness:add_delta_drops_playspace_publish",
         bridge_host_src.replace(
             "    m_playspace.yawRad = rcvr::NormalizeYawRad(m_playspace.yawRad + dYawRad);\n"
             "    if (m_shared) rcvr::WritePlayspace(m_shared, m_playspace);\n",
             "    m_playspace.yawRad = rcvr::NormalizeYawRad(m_playspace.yawRad + dYawRad);\n", 1),
         bridge_host_src, check_bridge_liveness_writers),
        ("bridge_liveness:set_drops_playspace_publish",
         bridge_host_src.replace(
             "    m_playspace = clean;\n"
             "    if (m_shared) rcvr::WritePlayspace(m_shared, m_playspace);\n",
             "    m_playspace = clean;\n", 1),
         bridge_host_src, check_bridge_liveness_writers),
        ("client_session:tick_timeout_ignores_running",
         session_src.replace("                if (m_vr && m_vr->Running()) {", "                if (false) {", 1),
         session_src, check_client_session_vr_state_resync),
        ("client_session:launch_steamvr_hides_start_failure",
         session_src.replace(
             "    if (m_closed.load(std::memory_order_acquire) || !VrOf()) return;\n"
             "    // Already streaming, for example when coming back from the desktop: the stream reports\n",
             "    // Already streaming, for example when coming back from the desktop: the stream reports\n", 1),
         session_src, check_client_session_vr_state_resync),
        ("client_session:restart_hides_start_failure",
         session_src.replace(
             "        if (!VrOf()) return;\n"
             "        {\n"
             "            std::lock_guard lock(m_mutex);\n"
             "            m_steamVrLaunchNs = rc::NowNs();\n"
             "        }\n"
             "        NotifyVrState(\"launching\", \"steamvr\", \"\");\n",
             "        {\n"
             "            std::lock_guard lock(m_mutex);\n"
             "            m_steamVrLaunchNs = rc::NowNs();\n"
             "        }\n"
             "        NotifyVrState(\"launching\", \"steamvr\", \"\");\n", 1),
         session_src, check_client_session_vr_state_resync),
        ("client_session:notify_launching_downgrades_running",
         session_src.replace(
             '        if (state == "launching" && (m_steamVrLaunchNs == 0 || (m_vr && m_vr->Running()))) {\n'
             '            // A "launching" that lands after the launch already resolved (stream running, or the\n'
             '            // "running" callback cleared the launch marker meanwhile) must not walk the state back.\n'
             '            m_steamVrLaunchNs = 0;\n'
             '            return;\n'
             '        }\n', "", 1),
         session_src, check_client_session_vr_state_resync),
        ("video_transport:drop_parity_burst_spread",
         # The parity datagram's spread wait sits in SendFrame's sendParity lambda; the data
         # datagram's own (same condition, earlier in the function) ends its batchDueNs on one
         # line, and that line break is what tells the two apart.
         transport_src.replace("} else if (burstSpreadNs > 0 && sent > 0 && (sent % 24) == 0 && totalDatagrams > 0) {\n"
                               "            const int64_t batchDueNs =\n"
                               "                frameStartNs +\n",
                               "} else if (false) {\n"
                               "            const int64_t batchDueNs =\n"
                               "                frameStartNs +\n", 1),
         transport_src, check_video_transport_burst_spread),
        ("vr_stream:slot_age_from_caller_clock",
         vr_src.replace("        const int64_t ageNow = rc::NowNs();\n", "", 1)
               .replace("double(ageNow - jobSince)", "double(now - jobSince)", 1)
               .replace("double(ageNow - sendSince)", "double(now - sendSince)", 1),
         vr_src, check_vr_stream_diag_ages),
        ("vr_stream:stale_flush_backlog_after_wipe",
         vr_src.replace("backlogBeforeWipeMs, m_sender.BudgetOverruns(),",
                        "double(m_sender.SendBacklogNs()) / 1e6, m_sender.BudgetOverruns(),", 1),
         vr_src, check_vr_stream_boundary_debt_and_flush_order),
        ("vr_stream:drop_diag_boundary_debt",
         vr_src.replace("motionPending %u, boundaryDebt %.1f ms", "motionPending %u", 1),
         vr_src, check_vr_stream_boundary_debt_and_flush_order),
        ("vr_stream:drop_diag_p99_tail",
         vr_src.replace(", encP99 %.1f ms, sendWaitP99 %.1f ms", "", 1),
         vr_src, check_vr_stream_boundary_debt_and_flush_order),
        ("vr_stream:drop_true_p99_tail",
         vr_src.replace(", lockP99=%.1f ms, convP99=%.1f ms, debtP99=%.1f ms", "", 1),
         vr_src, check_vr_stream_boundary_debt_and_flush_order),
        ("vr_stream:drop_stage_latency_publish",
         vr_src.replace("m_sender.SetStageLatency(stageLatency);", "", 1),
         vr_src, check_vr_stream_boundary_debt_and_flush_order),
        ("video_transport:drop_boundary_debt_measure",
         transport_src.replace(
             "m_lastBoundaryDebtNs.store(m_nextSendNs > boundaryNow ? m_nextSendNs - boundaryNow : 0,\n"
             "                                   std::memory_order_relaxed);", "", 1),
         transport_src, check_video_transport_boundary_debt),
        ("video_transport:drop_boundary_debt_mode_switch_reset",
         transport_src.replace("m_lastBoundaryDebtNs.store(0, std::memory_order_relaxed);", "", 1),
         transport_src, check_video_transport_boundary_debt),
        ("video_sender:drop_throughput_boundary_debt",
         sender_src.replace(", overruns %u, boundaryDebt %.1f ms", ", overruns %u", 1),
         sender_src, check_video_sender_boundary_debt_log),
        ("vr_stream:drop_live_fps_1s_update",
         vr_src.replace("m_lastGameFps.store(double(given1s) / diagSecs, std::memory_order_relaxed);", "", 1),
         vr_src, check_vr_stream_live_fps_1s),
        ("vr_stream:drop_pause_diag_reset",
         vr_src.replace("m_diagSinceNs = 0;", "", 1),
         vr_src, check_vr_stream_live_fps_1s),
        ("nvenc:wipe_cached_qp_after_reset",
         nvenc_src.replace("m_qpStats.Reset();",
                           "m_qpStats.Reset();\n            m_cachedAvgQp.store(m_qpStats.Mean(), std::memory_order_relaxed);", 1),
         nvenc_src, check_nvenc_guards),
        ("video_sender:loss_brake_climb_as_cut",
         sender_src.replace("else if (prevBrakeCap != 0 && brake.capKbps > prevBrakeCap)", "else if (false)", 1),
         sender_src, check_video_sender_loss_brake_log),
        ("video_sender:loss_brake_negative_hold",
         sender_src.replace("std::max<int64_t>(0, (m_brake.holdUntilNs - now + 500'000'000LL) / 1'000'000'000LL);",
                            "(m_brake.holdUntilNs - now) / 1000000000LL;", 1),
         sender_src, check_video_sender_loss_brake_log),
        ("remote_desktop_capture:drop_cancel_disconnect_guard",
         remote_capture_src.replace(
             "if (m_cancelled.load(std::memory_order_acquire)) {\n            Disconnect();\n            return DesktopCapture::Result::Lost;\n        }",
             "", 1),
         remote_capture_src, check_remote_desktop_capture_cancel_guard),
        ("desktop_stream:quiet_cancels_with_wait",
         desktop_src.replace("m_activeCapture->CancelIo(false);", "m_activeCapture->CancelIo();", 1),
         desktop_src, lambda x: check_desktop_stream_quiet_nonblocking(x, remote_capture_src, remote_h_src)),
        ("remote_desktop_capture:drop_nonblocking_early_return",
         remote_capture_src.replace("    if (!waitForExit) return;\n", "", 1),
         remote_capture_src, lambda x: check_desktop_stream_quiet_nonblocking(desktop_src, x, remote_h_src)),
        ("r33_a:init_entry_stopflag_check_dropped",
         remote_capture_src.replace("if (stopFlag && stopFlag->load(std::memory_order_acquire)) return false;", "", 1),
         remote_capture_src, lambda x: check_remote_desktop_capture_r33_rework(x, remote_h_src, desktop_src)),
        ("r33_a:callsite_drop_parent_flag",
         remote_capture_src.replace("remote->Init(device, monitor, outWidth, outHeight, &m_cancelled)",
                                    "remote->Init(device, monitor, outWidth, outHeight)", 1),
         remote_capture_src, lambda x: check_remote_desktop_capture_r33_rework(x, remote_h_src, desktop_src)),
        ("r33_a:cancelreq_ignore_stopflag",
         remote_capture_src.replace("return m_stopFlag != nullptr && m_stopFlag->load(std::memory_order_acquire);",
                                    "return false;", 1),
         remote_capture_src, lambda x: check_remote_desktop_capture_r33_rework(x, remote_h_src, desktop_src)),
        ("r33_a:header_stopflag_param_dropped",
         remote_h_src.replace("const std::atomic<bool>* stopFlag = nullptr", "", 1),
         remote_h_src, lambda x: check_remote_desktop_capture_r33_rework(remote_capture_src, x, desktop_src)),
        ("r33_b:drop_wait_named_pipe",
         remote_capture_src.replace("WaitNamedPipeW(videoPipe.c_str(), 2000)", "0", 1),
         remote_capture_src, lambda x: check_remote_desktop_capture_r33_rework(x, remote_h_src, desktop_src)),
        ("r33_b:drop_set_comm_timeouts",
         remote_capture_src.replace("SetCommTimeouts(h, &pipeTimeouts);", "", 1),
         remote_capture_src, lambda x: check_remote_desktop_capture_r33_rework(x, remote_h_src, desktop_src)),
        ("r33_b:re_add_thread_terminate",
         remote_capture_src.replace("THREAD_SET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE",
                                    "THREAD_TERMINATE | THREAD_SET_CONTEXT | THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE", 1),
         remote_capture_src, lambda x: check_remote_desktop_capture_r33_rework(x, remote_h_src, desktop_src)),
        ("r33_c:acquire_key_zero",
         remote_capture_src.replace("mutex->AcquireSync(1, leftMs)", "mutex->AcquireSync(0, leftMs)", 1),
         remote_capture_src, lambda x: check_remote_desktop_capture_r33_rework(x, remote_h_src, desktop_src)),
        ("r33_c:desktop_drop_gate_binding",
         desktop_src.replace("capture.SetDeviceGate(&deviceGate);", "", 1),
         desktop_src, lambda x: check_remote_desktop_capture_r33_rework(remote_capture_src, remote_h_src, x)),
        ("r33_c:desktop_drop_gate_lock",
         desktop_src.replace("std::unique_lock<std::timed_mutex> d3dGate(deviceGate, std::defer_lock);", "", 1),
         desktop_src, lambda x: check_remote_desktop_capture_r33_rework(remote_capture_src, remote_h_src, x)),
        ("r33_c:caller_double_release_abandoned",
         remote_capture_src.replace(
             "        // Abandoned ownership was already released back inside AcquireDesktopKeyedWithGate; releasing\n"
             "        // here too would double-release the keyed mutex, so the caller must not call ReleaseSync(0).",
             "        if (gateAcquire.abandoned) {\n"
             "            m_ringMutex[reply.slot]->ReleaseSync(0);\n"
             "        }", 1),
         remote_capture_src, lambda x: check_remote_desktop_capture_r33_rework(x, remote_h_src, desktop_src)),
        ("r33_c:helper_drop_abandoned_release",
         remote_capture_src.replace("        mutex->ReleaseSync(0);\n        out.abandoned = true;",
                                    "        out.abandoned = true;", 1),
         remote_capture_src, lambda x: check_remote_desktop_capture_r33_rework(x, remote_h_src, desktop_src)),
        ("r33_d:shutdown_cancel_nonblocking",
         remote_capture_src.replace("void RemoteDesktopCapture::Shutdown() {\n    CancelIo();",
                                    "void RemoteDesktopCapture::Shutdown() {\n    CancelIo(false);", 1),
         remote_capture_src, lambda x: check_remote_desktop_capture_r33_rework(x, remote_h_src, desktop_src)),
        ("setup:drop_get_message_loop",
         setup_src.replace("while (GetMessageW(&m, nullptr, 0, 0))", "while (false)", 1),
         setup_src, check_setup_message_loop),
        ("setup:drop_translate_message",
         setup_src.replace("TranslateMessage(&m);", "", 1),
         setup_src, check_setup_message_loop),
        ("setup:drop_dispatch_message",
         setup_src.replace("DispatchMessageW(&m);", "", 1),
         setup_src, check_setup_message_loop),
        ("setup:drop_lbuttonup_activate",
         setup_src.replace("if (at >= 0 && at == was) Activate(at);", "", 1),
         setup_src, check_setup_button_and_close_paths),
        ("setup:drop_cancel_button",
         setup_src.replace('AddButton(L"Cancel", 0, left, Close);', "", 1)
                  .replace("addBottomPair(ui.btnCancel, Close,", "addBottomPair(ui.btnCancel, [] {},", 1),
         setup_src, check_setup_button_and_close_paths),
        ("setup:drop_primary_update_button",
         setup_src.replace('AddButton(g.updating ? L"Update" : L"Install", 1, right, StartWork);', "", 1)
                  .replace("g.updating ? ui.btnUpdate : ui.btnInstall, 1, StartWork);",
                           "g.updating ? ui.btnUpdate : ui.btnInstall, 1, [] {});", 1),
         setup_src, check_setup_button_and_close_paths),
        ("setup:drop_remove_button",
         setup_src.replace('AddButton(L"Remove", 2, right, StartWork);', "", 1)
                  .replace("addBottomPair(ui.btnCancel, Close, ui.btnRemove, 2, StartWork);",
                           "addBottomPair(ui.btnCancel, Close, ui.btnRemove, 2, [] {});", 1),
         setup_src, check_setup_button_and_close_paths),
        ("setup:drop_close_destroy_window",
         setup_src.replace("void Close() { DestroyWindow(g.hwnd); }", "void Close() {}", 1),
         setup_src, check_setup_button_and_close_paths),
        ("setup:drop_wm_destroy_post_quit",
         setup_src.replace("case WM_DESTROY: PostQuitMessage(0); return 0;", "case WM_DESTROY: return 0;", 1),
         setup_src, check_setup_button_and_close_paths),
        ("setup:drop_cli_pack",
         setup_src.replace('if (args.size() == 3 && args[0] == L"--pack") return Pack(args[1], args[2]) ? 0 : 1;', "", 1),
         setup_src, check_setup_cli_pack_extract),
        ("setup:drop_cli_extract",
         setup_src.replace('if (args.size() == 2 && args[0] == L"--extract") return HasPayload() && Extract(args[1]) ? 0 : 1;', "", 1),
         setup_src, check_setup_cli_pack_extract),
        ("stream_server:dscp_default_ef",
         server_src.replace("constexpr int kDefaultTos = 0x88;", "constexpr int kDefaultTos = 0xB8;", 1),
         server_src, check_stream_server_round10),
        ("stream_server:dscp_ignore_override",
         server_src.replace("const int dscpTos = StreamDscpTos();", "const int dscpTos = 0xB8;", 1),
         server_src, check_stream_server_round10),
        ("stream_server:drop_prune_before_pending_insert",
         server_src.replace("            if (m_askedAt.size() >= kMaxDevices && m_askedAt.find(info.deviceId) == m_askedAt.end())\n                PruneDeviceState(now);\n", "", 1),
         server_src, check_stream_server_round10),
        ("video_sender:default_on_flag_opt_in",
         sender_src.replace("bool off = val[0] == '0' && val[1] == '\\0';", "bool off = !(val[0] == '1' && val[1] == '\\0');", 1),
         sender_src, check_video_sender_round10),
        ("video_sender:joint_fec_default_off",
         sender_src.replace('m_jointFecBudget = ReadEnvFlagDefaultOn("RINCAST_FEC_JOINT_BUDGET");',
                            "m_jointFecBudget = false;", 1),
         sender_src, check_video_sender_round10),
        ("video_sender:queue_pacing_default_off",
         sender_src.replace('m_queuePacing = ReadEnvFlagDefaultOn("RINCAST_QUEUE_PACING");',
                            "m_queuePacing = false;", 1),
         sender_src, check_video_sender_round10),
        ("video_sender:drop_queue_pacing_scale",
         sender_src.replace("const double scale = QueuePacingScale(",
                            "const double scale = 1.0; const double ignoredScale = QueuePacingScale(", 1),
         sender_src, check_video_sender_round10),
        ("video_sender:recovery_dedup_ignores_armed_window",
         sender_src.replace("(m_recoveryArmedNs != 0 && now - m_recoveryArmedNs < inFlightWindowNs);", "false;", 1),
         sender_src, check_video_sender_round10),
        ("video_sender:recovery_arm_not_timestamped",
         sender_src.replace("            m_lossGoodFrame = fb.lastGoodFrame;\n            m_recoveryArmedNs = now;\n",
                            "            m_lossGoodFrame = fb.lastGoodFrame;\n", 1),
         sender_src, check_video_sender_round10),
        ("video_sender:drop_unsent_recovery_disarm",
         sender_src.replace("            if (frame.keyframe || lossAnswer) {\n                // The recovery frame left the pipeline without being committed: let the\n                // next feedback arm a fresh episode instead of waiting out the window.\n                std::lock_guard lossLock(m_lossMutex);\n                m_recoveryArmedNs = 0;\n            }\n",
                            "", 1),
         sender_src, check_video_sender_round10),
        ("video_sender:drop_commit_recovery_disarm",
         sender_src.replace("            m_lastRecoveryNs = rc::NowNs();\n            m_recoveryArmedNs = 0;\n",
                            "            m_lastRecoveryNs = rc::NowNs();\n", 1),
         sender_src, check_video_sender_round10),
        ("video_sender:stats_steals_frames_lost",
         sender_src.replace("    s.lossAvg = m_lossAvg.load(std::memory_order_relaxed);  // PLAN-AUTO-TUNE",
                            "    m_stats.framesLost = 0;\n    s.lossAvg = m_lossAvg.load(std::memory_order_relaxed);  // PLAN-AUTO-TUNE", 1),
         sender_src, check_video_sender_round10),
        ("client_session:vr_rebuild_restarts_desktop_too",
         session_src.replace('if (type == "_vrRebuild") return ScheduleVideoRestart(true, false);',
                             'if (type == "_vrRebuild") return ScheduleVideoRestart(true, true);', 1),
         session_src, check_client_session_round10),
        ("client_session:ladder_rebuild_broadcast",
         session_src.replace('EnqueueLocked(json{{"type", "_vrRebuild"}});',
                             'EnqueueLocked(json{{"type", "_rebuild"}});', 1),
         session_src, check_client_session_round10),
        ("client_session:ladder_ignores_foveated_gate",
         session_src.replace("if (vrLive && !vrFoveated && (pcAuto.l7Autoscale || pcAuto.encodeScalePct == 0)) {",
                             "if (vrLive && (pcAuto.l7Autoscale || pcAuto.encodeScalePct == 0)) {", 1),
         session_src, check_client_session_round10),
        ("client_session:frames_lost_cumulative_report",
         session_src.replace('{"framesLost", framesLostDelta}', '{"framesLost", s.framesLost}', 1),
         session_src, check_client_session_round10),
        ("client_session:stop_vr_keeps_frames_lost_baseline",
         session_src.replace("        m_decodeProfileHoldUntilNs = 0;\n        m_lastFramesLostSent = 0;\n",
                             "        m_decodeProfileHoldUntilNs = 0;\n", 1),
         session_src, check_client_session_round10),
        ("client_session:status_snapshot_after_mutex",
         session_src.replace("    // Before taking m_mutex: the store mutex is held across a settings file write by any\n    // concurrent Update(), and m_mutex must never wait behind that disk I/O.\n    const Settings pcStatus = SettingsStore::Get().Snapshot();\n", "", 1)
                   .replace('        j["vr"]["autoscaleLevel"] = (pcStatus.l7Autoscale && !j["headsetFoveaEffective"].get<bool>())',
                            '        const Settings pcStatus = SettingsStore::Get().Snapshot();\n        j["vr"]["autoscaleLevel"] = (pcStatus.l7Autoscale && !j["headsetFoveaEffective"].get<bool>())', 1),
         session_src, check_client_session_round10),
        ("client_session:status_autoscale_ignores_fovea",
         session_src.replace('j["vr"]["autoscaleLevel"] = (pcStatus.l7Autoscale && !j["headsetFoveaEffective"].get<bool>())',
                             'j["vr"]["autoscaleLevel"] = pcStatus.l7Autoscale', 1),
         session_src, check_client_session_round10),
        ("nvenc:auto_two_pass_override_restored",
         nvenc_src.replace(
             "rc.multiPass = m_config.twoPass ? NV_ENC_TWO_PASS_QUARTER_RESOLUTION : NV_ENC_MULTI_PASS_DISABLED;",
             "const bool autoTwoPass = m_config.desktop && isModernRtx;\n"
             "        rc.multiPass = (m_config.twoPass || autoTwoPass) ? NV_ENC_TWO_PASS_QUARTER_RESOLUTION : NV_ENC_MULTI_PASS_DISABLED;",
             1),
         nvenc_src, check_nvenc_round10),
        ("nvenc:force_two_pass_always",
         nvenc_src.replace(
             "rc.multiPass = m_config.twoPass ? NV_ENC_TWO_PASS_QUARTER_RESOLUTION : NV_ENC_MULTI_PASS_DISABLED;",
             "rc.multiPass = NV_ENC_TWO_PASS_QUARTER_RESOLUTION;", 1),
         nvenc_src, check_nvenc_round10),
        ("nvenc:temporal_aq_in_vr",
         nvenc_src.replace("const bool canTemporalAq = m_config.desktop && GetCap(m_encoder, codec, NV_ENC_CAPS_SUPPORT_TEMPORAL_AQ) != 0;",
                           "const bool canTemporalAq = GetCap(m_encoder, codec, NV_ENC_CAPS_SUPPORT_TEMPORAL_AQ) != 0;", 1),
         nvenc_src, check_nvenc_round10),
        ("nvenc:drop_force_next_idr_after_empty_bitstream",
         nvenc_src.replace("                        m_forceNextIdr = true;\n                        ok = false;",
                           "                        ok = false;", 1),
         nvenc_src, check_nvenc_round10),
        ("nvenc:register_failure_forgets_forced_keyframe",
         nvenc_src.replace("        if (!reg) {\n            if (forceKeyframe) m_forceNextIdr = true;\n            return false;\n        }",
                           "        if (!reg) return false;", 1),
         nvenc_src, check_nvenc_round10),
        ("nvenc:lower_preset_reconfigures_in_place",
         nvenc_src.replace('        RC_LOGW("NVENC: preset P%d -> P%d needs a fresh encoder session; refusing in-place reconfigure",\n                previous, next);\n        return false;',
                           "        return true;", 1),
         nvenc_src, check_nvenc_round10),
        ("mf_encoder:drop_force_next_keyframe",
         mf_src.replace("const bool wantKeyframe = m_frameCount == 0 || m_forceNextKeyframe;",
                        "const bool wantKeyframe = m_frameCount == 0;", 1),
         mf_src, check_mf_round10),
        ("mf_encoder:recover_skips_flush",
         mf_src.replace("        m_transform->ProcessMessage(MFT_MESSAGE_COMMAND_FLUSH, 0);\n        m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);\n        m_pendingInputs.clear();",
                        "        m_transform->ProcessMessage(MFT_MESSAGE_NOTIFY_START_OF_STREAM, 0);\n        m_pendingInputs.clear();", 1),
         mf_src, check_mf_round10),
        ("mf_encoder:recover_forgets_idr",
         mf_src.replace("        m_frameCount = 0;\n        m_forceNextKeyframe = true;\n    }",
                        "        m_frameCount = 0;\n    }", 1),
         mf_src, check_mf_round10),
        ("mf_encoder:shutdown_keeps_force_keyframe",
         mf_src.replace("        m_timestamp = 0;\n        m_frameCount = 0;\n        m_forceNextKeyframe = false;\n",
                        "        m_timestamp = 0;\n        m_frameCount = 0;\n", 1),
         mf_src, check_mf_round10),
        ("mf_encoder:drop_priming_retry",
         mf_src.replace("            const bool canPrime = (!m_hasEmittedOutput && m_needInput > 0 && m_primingSubmitted < 2);",
                        "            const bool canPrime = false;", 1),
         mf_src, check_mf_round10),
        ("mf_encoder:drop_priming_outputs",
         mf_src.replace("                    if (!frame.data.empty()) {\n                        frame.timestamp = matched ? meta.frameTs : (m_frameCount > 0 ? m_frameCount - 1 : 0);",
                        "                    if (!frame.data.empty() && !(matched && meta.isPriming)) {\n                        frame.timestamp = matched ? meta.frameTs : (m_frameCount > 0 ? m_frameCount - 1 : 0);", 1),
         mf_src, check_mf_round10),
        ("amf:reintroduce_std_thread",
         amf_src.replace("#include <atomic>", "#include <atomic>\n#include <thread>", 1),
         amf_src, check_amf_round10),
        ("amf:roi_fallback_swallows_input_full",
         amf_src.replace("if (attachedRoi && res != AMF_OK && res != AMF_NEED_MORE_INPUT && res != AMF_INPUT_FULL) {",
                         "if (attachedRoi && res != AMF_OK) {", 1),
         amf_src, check_amf_round10),
        ("amf:input_full_no_drain",
         amf_src.replace("            DrainPendingOutputs();\n", "", 1),
         amf_src, check_amf_round10),
        ("amf:input_full_not_idr",
         amf_src.replace("            if (!requestedKeyframe) {\n                requestedKeyframe = true;\n                keyframe = true;\n                ApplyKeyframeProperties(surface);\n            }\n            applyLtr(surface);\n", "", 1),
         amf_src, check_amf_round10),
        ("amf:fast_yield_removed",
         amf_src.replace("            if (rc::NowNs() - startNs < kFastYieldNs)\n                SwitchToThread();\n            else\n                rc::SleepMs(1);",
                         "            rc::SleepMs(1);", 1),
         amf_src, check_amf_round10),
        ("amf:submit_fail_no_flush",
         amf_src.replace("            m_encoder->Flush();\n            DrainAfterFlush();\n            m_forceNextKeyframe = true;\n            return false;\n        }\n        m_frames++;",
                         "            m_forceNextKeyframe = true;\n            return false;\n        }\n        m_frames++;", 1),
         amf_src, check_amf_round10),
        ("stream_config:drop_periphery_requested",
         config_src.replace("        cfg.foveaPeripheryRequested = std::isfinite(chosenPeriphery) ? chosenPeriphery : autoPeriphery;\n", "", 1),
         config_src, check_stream_config_round10),
        ("stream_config:periphery_requested_after_clamp",
         config_src.replace("        cfg.foveaPeripheryRequested = std::isfinite(chosenPeriphery) ? chosenPeriphery : autoPeriphery;\n", "", 1)
                   .replace("        cfg.foveaPeriphery = periphery;\n",
                            "        cfg.foveaPeriphery = periphery;\n        cfg.foveaPeripheryRequested = std::isfinite(chosenPeriphery) ? chosenPeriphery : autoPeriphery;\n", 1),
         config_src, check_stream_config_round10),
        ("stream_server:prune_drops_approved_key",
         server_src.replace("            if (m_approved.find(it->first) == m_approved.end()) m_approvalKey.erase(it->first);\n",
                            "            m_approvalKey.erase(it->first);\n", 1),
         server_src, check_stream_server_round10),
        ("stream_server:backstop_drops_approved_key",
         server_src.replace("            if (m_approved.count(it->first)) continue;  // never drop an approved device's binding\n", "", 1),
         server_src, check_stream_server_round10),
        ("mf_encoder:clears_force_keyframe_before_submit",
         mf_src.replace("        if (wantKeyframe && m_codecApi) SetCodecValue(CODECAPI_AVEncVideoForceKeyFrame, 1, VT_UI4);\n",
                        "        if (wantKeyframe && m_codecApi) SetCodecValue(CODECAPI_AVEncVideoForceKeyFrame, 1, VT_UI4);\n        m_forceNextKeyframe = false;\n", 1),
         mf_src, check_mf_round10),
        ("mf_encoder:process_input_fail_skips_recover",
         mf_src.replace("        if (FAILED(m_transform->ProcessInput(0, sample.Get(), 0))) {\n            RecoverAfterStall();\n            return false;\n        }",
                        "        if (FAILED(m_transform->ProcessInput(0, sample.Get(), 0))) {\n            return false;\n        }", 1),
         mf_src, check_mf_round10),
        ("amf:drain_zero_timeout_removed",
         amf_src.replace("        if (timeoutProp) m_encoder->SetProperty(timeoutProp, int64_t(0));\n", "", 1),
         amf_src, check_amf_round10),
        ("amf:drain_timeout_not_restored",
         amf_src.replace("        if (timeoutProp) m_encoder->SetProperty(timeoutProp, int64_t(kQueryTimeoutMs));\n", "", 1),
         amf_src, check_amf_round10),
        ("amf:query_timeout_av1_missing",
         amf_src.replace("            case rc::VideoCodec::AV1: return AMF_VIDEO_ENCODER_AV1_QUERY_TIMEOUT;\n", "", 1),
         amf_src, check_amf_round10),
        ("vr_stream:meta_fifo_uses_current_job_frame_index",
         vr_src.replace("        send.frameIndex = static_cast<uint32_t>(matched.frameIndex);  // ROUND19 T1: pass the existing counter through",
                        "        send.frameIndex = static_cast<uint32_t>(job.frameIndex);", 1),
         vr_src, check_vr_stream_meta_fifo),
        ("vr_stream:priming_output_pops_fifo",
         vr_src.replace("        if (primingOutput && firstJobMeta) {", "        if (false && primingOutput && firstJobMeta) {", 1),
         vr_src, check_vr_stream_meta_fifo),
        ("vr_stream:meta_fifo_not_cleared_on_rebuild",
         vr_src.replace("            nextEncodeSeq = 0;\n            pendingMeta.clear();\n            firstJobMeta.reset();\n            encoder.reset();\n            encoder = CreateEncoder(device,",
                        "            nextEncodeSeq = 0;\n            encoder.reset();\n            encoder = CreateEncoder(device,", 1),
         vr_src, check_vr_stream_meta_fifo),
        ("vr_stream:priming_reuses_consumed_motion",
         vr_src.replace("        if (primingOutput && firstJobMeta) {\n"
                        "            matched = *firstJobMeta;\n"
                        "            matched.motionQueued = false;  // already consumed on the first output; don't wait twice\n"
                        "        } else if (!pendingMeta.empty()) {\n",
                        "        if (primingOutput && firstJobMeta) {\n"
                        "            matched = *firstJobMeta;\n"
                        "        } else if (!pendingMeta.empty()) {\n", 1),
         vr_src, check_vr_stream_meta_fifo),
        ("vr_stream:meta_fifo_blind_front_pop",
         vr_src.replace("            while (pendingMeta.size() > 1 && pendingMeta.front().encodeSeq < out.timestamp)\n"
                        "                pendingMeta.pop_front();\n", "", 1),
         vr_src, check_vr_stream_meta_fifo),
        ("vr_stream:meta_fifo_seq_not_assigned",
         vr_src.replace("        encoded.encodeSeq = nextEncodeSeq++;\n", "", 1),
         vr_src, check_vr_stream_meta_fifo),
        ("vr_stream:meta_fifo_seq_not_reset_on_failure",
         vr_src.replace("            nextEncodeSeq = 0;\n            pendingMeta.clear();\n            firstJobMeta.reset();\n            encoder.reset();\n            continue;\n",
                        "            pendingMeta.clear();\n            firstJobMeta.reset();\n            encoder.reset();\n            continue;\n", 1),
         vr_src, check_vr_stream_meta_fifo),
        ("client_session:kstats_snapshot_under_mutex",
         session_src.replace("        const Settings pcAuto = SettingsStore::Get().Snapshot();\n        std::unique_lock lock(m_mutex);\n",
                             "        std::unique_lock lock(m_mutex);\n        const Settings pcAuto = SettingsStore::Get().Snapshot();\n", 1),
         session_src, check_client_session_round101),
        ("client_session:runautotune_cbr_update_under_mutex",
         session_src.replace("            // Settings write does disk I/O: release m_mutex, serialize on m_syncMutex.\n"
                             "            lock.unlock();\n"
                             "            bool saved = false;\n"
                             "            {\n"
                             "                std::lock_guard syncLock(m_syncMutex);\n"
                             "                saved = SettingsStore::Get().Update([](Settings& s) { s.qualityProfileCbr = false; });\n"
                             "            }\n"
                             "            lock.lock();\n",
                             "            bool saved = SettingsStore::Get().Update([](Settings& s) { s.qualityProfileCbr = false; });\n", 1),
         session_src, check_client_session_round101),
        ("client_session:runautotune_fovea_update_under_mutex",
         session_src.replace("            lock.unlock();\n"
                             "            bool saved = false;\n"
                             "            {\n"
                             "                std::lock_guard syncLock(m_syncMutex);\n"
                             "                saved = EnableAutoFoveationLocked();\n"
                             "            }\n"
                             "            lock.lock();\n"
                             "            if (!saved) return;\n",
                             "            EnableAutoFoveationLocked();\n", 1),
         session_src, check_client_session_round101),
        ("client_session:fovea_failure_still_pushes",
         session_src.replace("            lock.lock();\n"
                             "            if (!saved) return;\n"
                             "            EnqueueLocked(json{{\"type\", \"_serverInfo\"}});\n",
                             "            lock.lock();\n"
                             "            EnqueueLocked(json{{\"type\", \"_serverInfo\"}});\n", 1),
         session_src, check_client_session_round101),
        ("client_session:enable_fovea_holds_mutex_around_update",
         session_src.replace("    uint64_t revision = 0;\n"
                             "    if (!SettingsStore::Get().Update([&](Settings& s) {\n"
                             "            revision = ApplyPcSettingsEdit(s, json{{\"foveatedEncoding\", true}});\n"
                             "        }))\n"
                             "        return false;\n"
                             "    std::lock_guard lock(m_mutex);\n",
                             "    uint64_t revision = 0;\n"
                             "    std::lock_guard lock(m_mutex);\n"
                             "    if (!SettingsStore::Get().Update([&](Settings& s) {\n"
                             "            revision = ApplyPcSettingsEdit(s, json{{\"foveatedEncoding\", true}});\n"
                             "        }))\n"
                             "        return false;\n", 1),
         session_src, check_client_session_round101),
        ("client_session:enable_fovea_throws_on_save_failure",
         session_src.replace("        return false;\n    std::lock_guard lock(m_mutex);\n    m_pcRevision = revision;\n",
                             "        throw std::runtime_error(\"Failed to save settings\");\n    std::lock_guard lock(m_mutex);\n    m_pcRevision = revision;\n", 1),
         session_src, check_client_session_round101),
        ("client_session:own_settings_update_under_mutex",
         session_src.replace("    std::lock_guard syncLock(m_syncMutex);\n"
                             "    uint64_t revision = 0;\n"
                             "    if (!SettingsStore::Get().Update([&](Settings& s) { revision = ApplyPcSettingsEdit(s, normalized); }))\n"
                             "        throw std::runtime_error(\"Failed to save settings\");\n"
                             "    const Settings s = SettingsStore::Get().Snapshot();\n"
                             "    const json values = s.ToJson(true);\n"
                             "    std::lock_guard lock(m_mutex);\n",
                             "    std::lock_guard lock(m_mutex);\n"
                             "    uint64_t revision = 0;\n"
                             "    if (!SettingsStore::Get().Update([&](Settings& s) { revision = ApplyPcSettingsEdit(s, normalized); }))\n"
                             "        throw std::runtime_error(\"Failed to save settings\");\n"
                             "    const Settings s = SettingsStore::Get().Snapshot();\n"
                             "    const json values = s.ToJson(true);\n", 1),
         session_src, check_client_session_round101),
        ("client_session:apply_info_locks_mutex_across_store",
         session_src.replace("    std::lock_guard syncLock(m_syncMutex);\n    if (!ValidSettingsUpdateEnvelope(m, m_pcKeyRevisions)) return false;\n",
                             "    std::lock_guard lock(m_mutex);\n    if (!ValidSettingsUpdateEnvelope(m, m_pcKeyRevisions)) return false;\n", 1),
         session_src, check_client_session_round101),
        ("client_session:apply_info_mutates_revisions",
         session_src.replace("            const auto issuedIt = m_pcKeyRevisions.find(key);\n"
                             "            const uint64_t pcIssued = issuedIt == m_pcKeyRevisions.end() ? 0 : issuedIt->second;\n"
                             "            if (!valid || theirs > pcIssued || (m_ownedSettings.count(key) > 0 && theirs < pcIssued))\n",
                             "            if (!valid || theirs > m_pcKeyRevisions[key] ||\n"
                             "                (m_ownedSettings.count(key) > 0 && theirs < m_pcKeyRevisions[key]))\n", 1),
         session_src, check_client_session_round101),
        ("client_session:owned_settings_mutates_revisions",
         session_src.replace("        if (revisions) {\n"
                             "            const auto it = m_pcKeyRevisions.find(k);\n"
                             "            (*revisions)[k] = it == m_pcKeyRevisions.end() ? 0 : it->second;\n"
                             "        }\n",
                             "        if (revisions) (*revisions)[k] = m_pcKeyRevisions[k];\n", 1),
         session_src, check_client_session_round101),
        ("client_session:ui_snapshot_under_mutex",
         session_src.replace("    std::lock_guard syncLock(m_syncMutex);\n    const Settings s = SettingsStore::Get().Snapshot();\n    std::lock_guard lock(m_mutex);\n",
                             "    std::lock_guard lock(m_mutex);\n    const Settings s = SettingsStore::Get().Snapshot();\n", 1),
         session_src, check_client_session_round101),
        ("client_session:choosecodec_snapshots_under_lock",
         session_src.replace("    if (pref == \"auto\") pref = pc.codec;",
                             "    if (pref == \"auto\") pref = SettingsStore::Get().Snapshot().codec;", 1),
         session_src, check_client_session_round101),
        ("client_session:adopt_takes_mutex_across_store",
         session_src.replace("    std::lock_guard syncLock(m_syncMutex);\n"
                             "    ClientStreamSettings settings;\n"
                             "    std::map<std::string, json> owned;\n"
                             "    {\n"
                             "        std::lock_guard lock(m_mutex);\n"
                             "        settings = m_settings;\n"
                             "        owned = m_ownedSettings;\n"
                             "    }\n"
                             "    return AdoptHeadsetOwnedSettingsLocked(settings, owned);\n",
                             "    std::lock_guard lock(m_mutex);\n"
                             "    return AdoptHeadsetOwnedSettingsLocked(m_settings, m_ownedSettings);\n", 1),
         session_src, check_client_session_round101),
        ("http:drop_redirect_option_gate",
         http_src.replace(
             "BOOL ok = WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE, &disableRedirects, sizeof(disableRedirects));",
             "WinHttpSetOption(request, WINHTTP_OPTION_DISABLE_FEATURE, &disableRedirects, sizeof(disableRedirects));\n        BOOL ok = TRUE;", 1),
         http_src, check_http_guards),
        ("http:mid_body_read_error_returns_200",
         http_src.replace("            if (readError) {\n                res.status = 0;\n                res.body.clear();\n            }\n", "", 1),
         http_src, check_http_guards),
        ("firewall:safearray_unchecked_elem_type",
         fw_src.replace("        const VARTYPE elemType = v.vt & VT_TYPEMASK;\n        if (elemType == VT_VARIANT) {", "        if (true) {", 1),
         fw_src, check_firewall_guards),
        ("firewall:usb_open_ignores_block_rules",
         fw_src.replace("(discAllowed | discUsbAllowed) & ~(discBlocked | discUsbBlocked)",
                        "discAllowed | discUsbAllowed", 1)
         .replace("(streamAllowed | streamUsbAllowed) & ~(streamBlocked | streamUsbBlocked)",
                  "streamAllowed | streamUsbAllowed", 1),
         fw_src, check_firewall_guards),
        ("cloud_client:stop_leaks_rendezvous_handler",
         cloud_src.replace("    if (m_server) m_server->SetRendezvousHandler({});\n", "", 1),
         cloud_src, check_cloud_client_guards),
        ("cloud_client:run_wait_for_without_predicate",
         cloud_src.replace("            if (!m_running) break;\n            m_cv.wait_for(lock, std::chrono::seconds(5));",
                           "            m_cv.wait_for(lock, std::chrono::seconds(5));", 1),
         cloud_src, check_cloud_client_guards),
        ("cloud_client:run_wait_drops_later_break",
         cloud_src.replace("            if (!m_running) break;\n            if (m_accessToken.empty()) continue;\n",
                           "            if (m_accessToken.empty()) continue;\n", 1),
         cloud_src, check_cloud_client_guards),
        ("cloud_client:signin_store_tokens_without_refresh_mutex",
         cloud_src.replace("    {\n        std::lock_guard refreshLock(m_refreshMutex);\n        stored = StoreTokens(tokens, url);\n    }\n    if (!stored) return \"The server address changed. Please try again.\";\n    Wake();",
                           "    stored = StoreTokens(tokens, url);\n    Wake();", 1),
         cloud_src, check_cloud_client_guards),
        ("cloud_client:signout_keeps_stale_error_and_expiry",
         cloud_src.replace("            m_accessExpiresNs = 0;\n            m_status = \"signed_out\";\n", "            m_status = \"signed_out\";\n", 1),
         cloud_src, check_cloud_client_guards),
        ("port_mapper:unmap_keeps_stale_status",
         pm_src.replace("        m_status.clear();\n", "", 1),
         pm_src, check_port_mapper_guards),
        ("port_mapper:upnp_allows_zero_external_ip",
         pm_src.replace("|| ext.v6 || ext.ip == 0)", "|| ext.v6)", 1),
         pm_src, check_port_mapper_guards),
        ("port_mapper:start_thread_uncaught",
         pm_src.replace("    try {\n        m_thread = std::thread([this] { Run(); });\n    } catch (...) {\n        m_running = false;\n    }",
                        "    m_thread = std::thread([this] { Run(); });", 1),
         pm_src, check_port_mapper_guards),
        ("desktop_r12:drop_converter_reset",
         desktop_src.replace("            converter = ColorConverter{};\n", "", 1),
         desktop_src, check_desktop_stream_round12),
        ("desktop_r12:drop_waitns_cap",
         desktop_src.replace("        waitNs = std::min<int64_t>(waitNs, 33'000'000);\n", "", 1),
         desktop_src, check_desktop_stream_round12),
        ("desktop_r12:force_two_pass",
         desktop_src.replace("ec.twoPass = !m_config.cheapEncode;", "ec.twoPass = true;", 1),
         desktop_src, check_desktop_stream_round12),
        ("mic_r12:header_drops_mutex",
         audio_h_src.replace("    std::mutex m_pushMutex;  // serializes PushPacket/PushRedundancy against Start/Stop\n", "", 1),
         audio_h_src, check_mic_player_header_round12),
        ("mic_r12:start_unlocked",
         audio_src.replace(
             extract_function(audio_src, "bool MicPlayer::Start("),
             extract_function(audio_src, "bool MicPlayer::Start(").replace("std::lock_guard lock(m_pushMutex);", "", 1),
             1,
         ),
         audio_src, check_mic_player_round12),
        ("mic_r12:stop_joins_under_mutex",
         audio_src.replace(
             "    {\n        std::lock_guard lock(m_pushMutex);\n        m_running = false;\n    }\n    if (m_thread.joinable()) m_thread.join();",
             "    std::lock_guard lock(m_pushMutex);\n    m_running = false;\n    if (m_thread.joinable()) m_thread.join();", 1),
         audio_src, check_mic_player_round12),
        ("mic_r12:push_packet_unlocked",
         audio_src.replace(
             "    if (!payload || size <= sizeof(rc::AudioPacketHeader)) return;\n    std::lock_guard lock(m_pushMutex);\n    if (!m_running) return;",
             "    if (!payload || size <= sizeof(rc::AudioPacketHeader) || !m_running) return;", 1),
         audio_src, check_mic_player_round12),
        ("mic_r12:push_redundancy_unlocked",
         audio_src.replace(
             "    if (!payload || size <= sizeof(rc::AudioPacketHeader)) return;\n    std::lock_guard lock(m_pushMutex);\n    if (!m_running || !m_redundancyEnabled) return;",
             "    if (!payload || size <= sizeof(rc::AudioPacketHeader) || !m_running || !m_redundancyEnabled) return;", 1),
         audio_src, check_mic_player_round12),
        ("server_r12:unlock_before_handover",
         server_src.replace("    m_session = session;\n", "    m_session = session;\n    lock.unlock();\n", 1)
                   .replace("    });\n    lock.unlock();\n", "    });\n", 1),
         server_src, check_stream_server_round12),
        ("server_r12:send_welcome_under_mutex",
         server_src.replace("    lock.unlock();\n\n    m_socket.SendTo(from, welcomeBytes.data(), welcomeBytes.size());",
                            "    m_socket.SendTo(from, welcomeBytes.data(), welcomeBytes.size());\n    lock.unlock();", 1),
         server_src, check_stream_server_round12),
        ("service_r12:drop_stop_event_reset",
         service_src.replace("    if (ev) ResetEvent(ev);\n", "", 1),
         service_src, check_service_stop_event_round12),
        ("capture_host_r12:input_pipe_no_stop_check",
         input_pipe_src.replace(
             "        if (hooks.verifyPeer && hooks.verifyPeer(pipe, expectedStreamer, requireSignature, nullptr) &&\n"
             "            !stop.load(std::memory_order_acquire)) {",
             "        if (hooks.verifyPeer && hooks.verifyPeer(pipe, expectedStreamer, requireSignature, nullptr)) {", 1),
         input_pipe_src, check_input_pipe_server_round12),
        # Round 15: an empty std::function throws, and nothing in the loop catches, so the
        # guard is what keeps a missing hook from aborting a SYSTEM process.
        ("capture_host_r15:input_pipe_verify_no_null_guard",
         input_pipe_src.replace(
             "        if (hooks.verifyPeer && hooks.verifyPeer(pipe, expectedStreamer, requireSignature, nullptr) &&",
             "        if (hooks.verifyPeer(pipe, expectedStreamer, requireSignature, nullptr) &&", 1),
         input_pipe_src, check_input_pipe_server_round12),
        ("capture_host_r12:input_pipe_flush_on_disconnect",
         input_pipe_src.replace(
             "        DisconnectNamedPipe(pipe);\n    }\n}",
             "        FlushFileBuffers(pipe);\n        DisconnectNamedPipe(pipe);\n    }\n}",
             1,
         ),
         input_pipe_src, check_input_pipe_server_round12),
        ("capture_host_r12:video_reply_no_stop_check",
         capture_main_src.replace("        if (g_stop.load(std::memory_order_acquire)) break;\n", "", 1),
         capture_main_src, check_capture_host_main_round12),
        ("capture_host_r12:video_accept_no_stop_check",
         capture_main_src.replace(
             "            if (g_stop.load(std::memory_order_acquire)) {\n"
             "                DisconnectNamedPipe(vpipe);\n"
             "                CloseHandle(vpipe);\n"
             "                break;\n"
             "            }\n", "", 1),
         capture_main_src, check_capture_host_main_round12),
        # Phase 2 Track C: live eye-gaze arbitration must ignore flags == 0 / non-finite samples
        # (Pitfall #1: timeout center packets must not refresh the external timestamp) and feed
        # the live external freshness into BuildAutoTuneInput.
        ("client_session_eye:on_external_untracked_refreshes_ts",
         session_src.replace("const bool valid = (gaze.flags != 0) && IsFiniteGaze(gaze);",
                             "const bool valid = true;", 1),
         session_src, check_client_session_eye_gaze_arbitration),
        ("client_session_eye:builtin_zero_flags_accepted",
         session_src.replace("if (builtinG.flags != 0 && IsFiniteGaze(builtinG)) {",
                             "if (IsFiniteGaze(builtinG)) {", 1),
         session_src, check_client_session_eye_gaze_arbitration),
        ("client_session_eye:runautotune_external_const_false",
         session_src.replace("BuildAutoTuneInput(eff, st, m_vr ? m_vr->Config() : VrStreamConfig{}, externalLive)",
                             "BuildAutoTuneInput(eff, st, m_vr ? m_vr->Config() : VrStreamConfig{}, false)", 1),
         session_src, check_client_session_eye_gaze_arbitration),
        ("client_session_eye:tick_skips_reevaluate",
         session_src.replace('        ReevaluateEyeGaze(rc::NowNs());\n        stats["rttMs"] = m_connection->Stats().rttMs;',
                             '        stats["rttMs"] = m_connection->Stats().rttMs;', 1),
         session_src, check_client_session_eye_gaze_arbitration),
        # Phase 2 Track B/C: resolution-budget wiring. Dropping the argument, zeroing it at
        # the call site, hardcoding 0 inside the builder, or removing the builder parameter
        # each silently return the Auto periphery to the legacy double-shrink path.
        ("resolution_budget:session_drops_budget_arg",
         session_src.replace("externalEyesActive, devProfile.safeEncodePxPerSec);",
                             "externalEyesActive);", 1),
         session_src, check_resolution_budget_session),
        ("resolution_budget:session_zero_budget",
         session_src.replace("externalEyesActive, devProfile.safeEncodePxPerSec);",
                             "externalEyesActive, 0);", 1),
         session_src, check_resolution_budget_session),
        ("resolution_budget:config_hardcodes_zero",
         config_src.replace("externalEyesActive, safeEncodePxPerSec, rpiActive, allowMultiSlice)",
                            "externalEyesActive, 0, rpiActive, allowMultiSlice)", 1),
         config_src, check_resolution_budget_config),
        ("resolution_budget:config_drops_param",
         config_src.replace("bool externalEyesActive = false,\n                                                uint64_t safeEncodePxPerSec = 0) {",
                            "bool externalEyesActive = false) {", 1),
         config_src, check_resolution_budget_config),
        # Log verbosity wiring: every link of PC sink -> settings handler -> session relay ->
        # headset pump/file gate, each with a mutation that must be rejected.
        ("log_verbosity:session_drops_sendlogcontrol",
         session_src.replace("    SendLogControl();\n}", "\n}", 1),
         session_src, check_log_verbosity_wiring_session),
        ("log_verbosity:session_sendlogcontrol_drops_clamp",
         session_src.replace("std::clamp(s.logLevel, 0, 2)", "s.logLevel", 1),
         session_src, check_log_verbosity_wiring_session),
        ("log_verbosity:session_sendlogcontrol_drops_record",
         session_src.replace('{"record", s.recordLogs},\n                 ', "", 1),
         session_src, check_log_verbosity_wiring_session),
        ("log_verbosity:session_sendlogcontrol_wrong_type",
         session_src.replace("rc::msg::kLogControl", "rc::msg::kServerInfo", 1),
         session_src, check_log_verbosity_wiring_session),
        ("log_verbosity:session_hmd_filter_bypassed",
         session_src.replace("logfilter::FilterHmdLogChunk(text, pc.logLevel, sink.carry, last)", "text", 1),
         session_src, check_log_verbosity_wiring_session),
        ("log_verbosity:app_sink_gate_removed",
         app_src.replace("    if (!logfilter::KeepsOwnLine(g_logLevel.load(std::memory_order_relaxed), level, text)) return;\n", "", 1),
         app_src, check_log_verbosity_wiring_app),
        ("log_verbosity:app_handler_store_removed",
         app_src.replace(LOG_STORE_TEXT, "", 1),
         app_src, check_log_verbosity_wiring_app),
        ("log_verbosity:app_store_after_side_effects",
         app_src.replace(LOG_STORE_TEXT + "        const std::string error = ApplySettingSideEffects(changes);",
                         "        const std::string error = ApplySettingSideEffects(changes);\n" + LOG_STORE_TEXT, 1),
         app_src, check_log_verbosity_wiring_app),
        ("log_verbosity:app_store_before_persist",
         app_src.replace(LOG_STORE_TEXT, "", 1).replace(
             "            if (auto session = m_server.ActiveSession()) session->OwnSyncedSettings(changes);",
             "            g_logLevel.store(logfilter::ClampDetail(SettingsStore::Get().Snapshot().logLevel),\n"
             "                             std::memory_order_relaxed);\n"
             "            if (auto session = m_server.ActiveSession()) session->OwnSyncedSettings(changes);", 1),
         app_src, check_log_verbosity_wiring_app),
        ("log_verbosity:app_store_back_in_side_effects",
         app_src.replace(LOG_STORE_TEXT, "", 1).replace(
             "milestone whitelist.\n    return error;",
             "milestone whitelist.\n    g_logLevel.store(logfilter::ClampDetail(SettingsStore::Get().Snapshot().logLevel),\n"
             "                     std::memory_order_relaxed);\n    return error;", 1),
         app_src, check_log_verbosity_wiring_app),
        # P2-b: one negative needle per demoted telemetry line (revert RC_LOGD -> RC_LOGI).
        ("log_demotion:sender_throughput_reverted",
         sender_src.replace('RC_LOGD("Stream %u throughput:', 'RC_LOGI("Stream %u throughput:', 1),
         sender_src, lambda x: check_log_telemetry_demotions(x, vr_src, hmd_app_src, stream_client_src)),
        ("log_demotion:sender_latency_reverted",
         sender_src.replace('RC_LOGD("Stream %u latency:', 'RC_LOGI("Stream %u latency:', 1),
         sender_src, lambda x: check_log_telemetry_demotions(x, vr_src, hmd_app_src, stream_client_src)),
        ("log_demotion:vr_diag_reverted",
         vr_src.replace('RC_LOGD("rc diag 1s:', 'RC_LOGI("rc diag 1s:', 1),
         vr_src, lambda x: check_log_telemetry_demotions(sender_src, x, hmd_app_src, stream_client_src)),
        ("log_demotion:vr_diag_lost_reverted",
         vr_src.replace('RC_LOGD("rc diag 1s lost:', 'RC_LOGI("rc diag 1s lost:', 1),
         vr_src, lambda x: check_log_telemetry_demotions(sender_src, x, hmd_app_src, stream_client_src)),
        ("log_demotion:vr_motion_reverted",
         vr_src.replace('RC_LOGD("rc motion 1s:', 'RC_LOGI("rc motion 1s:', 1),
         vr_src, lambda x: check_log_telemetry_demotions(sender_src, x, hmd_app_src, stream_client_src)),
        ("log_demotion:hmd_fov_cmp_reverted",
         hmd_app_src.replace('RC_LOGD("%s", cmp);', 'RC_LOGI("%s", cmp);', 1),
         hmd_app_src, lambda x: check_log_telemetry_demotions(sender_src, vr_src, x, stream_client_src)),
        ("log_demotion:hmd_vr_diag_reverted",
         hmd_app_src.replace('RC_LOGD("rc vr diag 1s:', 'RC_LOGI("rc vr diag 1s:', 1),
         hmd_app_src, lambda x: check_log_telemetry_demotions(sender_src, vr_src, x, stream_client_src)),
        ("log_demotion:client_vr_rx_reverted",
         stream_client_src.replace('RC_LOGD("rc vr rx 1s:', 'RC_LOGI("rc vr rx 1s:', 1),
         stream_client_src, lambda x: check_log_telemetry_demotions(sender_src, vr_src, hmd_app_src, x)),
        ("log_verbosity:headset_pump_gate_removed",
         hmd_app_src.replace("    if (!m_logRecord.load(std::memory_order_relaxed)) return;\n", "", 1),
         hmd_app_src, check_log_verbosity_wiring_headset),
        ("log_verbosity:headset_logcontrol_parse_inlined_again",
         # Round-3 P1-1: the semantic rollback this needle exists to catch. Re-inlining the parse
         # as two direct json reads is exactly the P2-6 bug - JsonInt and the ternary both return
         # the same thing for "the field is missing" and "the field is there but is the wrong
         # type", so {"level":"full"} becomes 2 (the firehose re-opens) and {"record":"no"} becomes
         # the default true (a headset the PC just silenced starts writing again), and neither is
         # reported as malformed. Dropping the ResolveLogControl call is what makes it observable.
         hmd_app_src.replace(
             "        const rv::LogControlRequest req =\n"
             "            rv::ResolveLogControl(hasRecord, recordIsBool, recordIsBool ? recordIt->get<bool>() : false,\n"
             "                                  hadRecord, hasLevel, levelIsInt, levelIsInt ? levelIt->get<int>() : 0);\n"
             "        const bool record = req.record;\n"
             "        const int level = req.level;\n",
             "        const bool record = recordIsBool ? recordIt->get<bool>() : rv::kDefaultLogRecord;\n"
             "        const int level = JsonInt(m, \"level\", rv::kDefaultLogLevel);\n", 1),
         hmd_app_src, check_log_verbosity_wiring_headset),
        ("log_verbosity:headset_malformed_warn_removed",
         hmd_app_src.replace(
             '        if (req.recordMalformed || req.levelMalformed)\n'
             '            RC_LOGW("Log control: malformed field ignored (record=%d level=%d), applied record=%d level=%d",\n'
             '                    int(req.recordMalformed), int(req.levelMalformed), record ? 1 : 0, level);\n',
             "", 1),
         hmd_app_src, check_log_verbosity_wiring_headset),
        ("log_verbosity:headset_malformed_warn_drops_record_flag",
         hmd_app_src.replace("if (req.recordMalformed || req.levelMalformed)",
                             "if (req.levelMalformed)", 1),
         hmd_app_src, check_log_verbosity_wiring_headset),
        ("log_verbosity:headset_malformed_warn_drops_level_flag",
         hmd_app_src.replace("if (req.recordMalformed || req.levelMalformed)",
                             "if (req.recordMalformed)", 1),
         hmd_app_src, check_log_verbosity_wiring_headset),
        ("log_verbosity:headset_malformed_warn_moved_to_notice",
         hmd_app_src.replace(
             '        if (req.recordMalformed || req.levelMalformed)\n'
             '            RC_LOGW("Log control: malformed field ignored (record=%d level=%d), applied record=%d level=%d",\n'
             '                    int(req.recordMalformed), int(req.levelMalformed), record ? 1 : 0, level);\n',
             "", 1).replace(
             "    } else if (type == rc::msg::kNotice) {\n",
             '    } else if (type == rc::msg::kNotice) {\n'
             '        if (req.recordMalformed || req.levelMalformed)\n'
             '            RC_LOGW("Log control: malformed field ignored (record=%d level=%d), applied record=%d level=%d",\n'
             '                    int(req.recordMalformed), int(req.levelMalformed), record ? 1 : 0, level);\n', 1),
         hmd_app_src, check_log_verbosity_wiring_headset),
        ("log_verbosity:headset_malformed_warn_swapped_args",
         hmd_app_src.replace(
             "int(req.recordMalformed), int(req.levelMalformed), record ? 1 : 0, level",
             "int(req.levelMalformed), int(req.recordMalformed), record ? 1 : 0, level", 1),
         hmd_app_src, check_log_verbosity_wiring_headset),
        ("log_verbosity:headset_sink_gate_always_true",
         hmd_file_log_src.replace("if (g_logRecord.load(std::memory_order_relaxed) &&\n        ShouldWriteLogLine(g_logLevel.load(std::memory_order_relaxed), level)) {",
                                  "if (true) {", 1),
         hmd_file_log_src, check_log_verbosity_wiring_filelog),
        ("service_autostart:delayed_true",
         service_src.replace("delayed.fDelayedAutostart = FALSE;", "delayed.fDelayedAutostart = TRUE;", 1),
         service_src, check_service_autostart_not_delayed),
        ("service_autostart:open_error_blind_create",
         service_src.replace("} else if (GetLastError() == ERROR_SERVICE_DOES_NOT_EXIST) {", "} else {", 1),
         service_src, check_service_autostart_not_delayed),
        ("service_autostart:ignore_config2_return",
         service_src.replace("return ok ? 0 : 1;", "return 0;", 1),
         service_src, check_service_autostart_not_delayed),
        ("osc_eye:allow_listen_port_zero",
         osc_src.replace("if (cfg.port == 0) {\n        outErr = WSAEINVAL;", "if (false) {\n        outErr = WSAEINVAL;", 1),
         osc_src, check_osc_eye_receiver_contracts),
        ("osc_eye:subscribe_allows_listen",
         osc_src.replace("if (rt.cfg.mode != OscTransportMode::Subscribe) return false;", "if (false) return false;", 1),
         osc_src, check_osc_eye_receiver_contracts),
        ("osc_eye:drop_session_active_recheck",
         osc_src.replace("if (trackedGaze && !m_sessionActive.load(std::memory_order_acquire)) continue;", "", 1),
         osc_src, check_osc_eye_receiver_contracts),
        # R33 P1 chain A: encoder-capability wiring, RPI eligibility, auto-1:1 foveated flag,
        # hwFallback/MF-probe semantics, MF retryable startup, AMF atomic flag.
        ("r33_p1_hwfallback_unconditional",
         encoder_cpp_src.replace(
             "const bool mfOk = MfProbe(device, caps);\n    caps.hwFallback = ResolveHwFallback(wantedHw, mfOk);",
             "MfProbe(device, caps);\n    caps.hwFallback = wantedHw;", 1),
         encoder_cpp_src, lambda x: check_p1_encoder_config(encoder_h_src, x, nvenc_src, config_src, mf_src, amf_src)),
        ("r33_p1_nvenc_probe_skips_rpi",
         nvenc_src.replace(
             "if (caps.hevc) caps.hevcRpi = GetCap(enc, hevcGuid, NV_ENC_CAPS_SUPPORT_REF_PIC_INVALIDATION) != 0;\n    if (caps.av1) caps.av1Rpi = GetCap(enc, av1Guid, NV_ENC_CAPS_SUPPORT_REF_PIC_INVALIDATION) != 0;",
             "caps.hevcRpi = false;\n    caps.av1Rpi = false;", 1),
         nvenc_src, lambda x: check_p1_encoder_config(encoder_h_src, encoder_cpp_src, x, config_src, mf_src, amf_src)),
        ("r33_p1_rpi_first_call_hardcoded_false",
         config_src.replace("safeEncodePxPerSec, rpiActive, allowMultiSlice)",
                            "safeEncodePxPerSec, false, allowMultiSlice)", 1),
         config_src, lambda x: check_p1_encoder_config(encoder_h_src, encoder_cpp_src, nvenc_src, x, mf_src, amf_src)),
        ("r33_p1_rpi_hevc_fallback_hardcoded_false",
         config_src.replace("ResolveRpiActive(enc, dec, rc::VideoCodec::HEVC)", "false", 1),
         config_src, lambda x: check_p1_encoder_config(encoder_h_src, encoder_cpp_src, nvenc_src, x, mf_src, amf_src)),
        ("r33_p1_rpi_resolver_renamed",
         config_src.replace(
             "inline bool ResolveRpiActive(const EncoderCaps& enc, const ClientCaps& dec, rc::VideoCodec codec) {",
             "inline bool ResolveRpiActiveDisabled(const EncoderCaps& enc, const ClientCaps& dec, rc::VideoCodec codec) {", 1),
         config_src, lambda x: check_p1_encoder_config(encoder_h_src, encoder_cpp_src, nvenc_src, x, mf_src, amf_src)),
        ("r33_p1_auto11_keeps_foveated_flag",
         config_src.replace("            cfg.foveated = false;\n", "", 1),
         config_src, lambda x: check_p1_encoder_config(encoder_h_src, encoder_cpp_src, nvenc_src, x, mf_src, amf_src)),
        ("r33_p1_caps_drops_rpi_field",
         encoder_h_src.replace("    bool hevcRpi = false;\n", "", 1),
         encoder_h_src, lambda x: check_p1_encoder_config(x, encoder_cpp_src, nvenc_src, config_src, mf_src, amf_src)),
        ("r33_p1_hwfallback_helper_renamed",
         encoder_h_src.replace("inline bool ResolveHwFallback(", "inline bool ResolveHwFallbackDisabled(", 1),
         encoder_h_src, lambda x: check_p1_encoder_config(x, encoder_cpp_src, nvenc_src, config_src, mf_src, amf_src)),
        ("r33_p1_mf_one_shot_static",
         mf_src.replace(
             "std::atomic<bool> g_mfStarted{false};\nstd::mutex g_mfStartMutex;\n\nvoid EnsureMfStarted() {\n    if (g_mfStarted.load(std::memory_order_acquire)) return;\n    std::lock_guard<std::mutex> lock(g_mfStartMutex);\n    if (g_mfStarted.load(std::memory_order_acquire)) return;\n    // MFStartup only counts as started when it succeeds; a failure leaves the flag clear so\n    // the next call retries instead of the old one-shot static locking the backend out.\n    if (SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_FULL))) {\n        g_mfStarted.store(true, std::memory_order_release);\n    }\n}",
             "void EnsureMfStarted() {\n    static bool started = [] { return SUCCEEDED(MFStartup(MF_VERSION, MFSTARTUP_FULL)); }();\n    (void)started;\n}", 1),
         mf_src, lambda x: check_p1_encoder_config(encoder_h_src, encoder_cpp_src, nvenc_src, config_src, x, amf_src)),
        ("r33_p1_amf_plain_bool_flag",
         amf_src.replace("std::atomic<bool> m_lastNeedMoreInput{false};", "bool m_lastNeedMoreInput = false;", 1),
         amf_src, lambda x: check_p1_encoder_config(encoder_h_src, encoder_cpp_src, nvenc_src, config_src, mf_src, x)),
        # T2.4 batch 3: per-codec RPI wiring, vendor fallback state, desktop meta FIFO, AMF
        # bitrate return check, MF backend label on miss, and session downgrade recompute.
        ("t24_app_dict_drops_vendor_fallback",
         app_src.replace('"vendorFallback", m_caps.vendorFallback}', "", 1),
         app_src, lambda x: check_t24_wiring(x, session_src, desktop_src, amf_src)),
        ("t24_session_downgrade_skips_rpi_recompute",
         session_src.replace("ResolveRpiActive(encNow, caps, cfg.codec)", "false", 1),
         session_src, lambda x: check_t24_wiring(app_src, x, desktop_src, amf_src)),
        ("t24_desktop_meta_fifo_push_removed",
         desktop_src.replace(
             "if (pendingMeta.size() >= kPendingMetaMax) pendingMeta.pop_front();\n                    pendingMeta.push_back(curMeta);\n                    continue;",
             "continue;", 1),
         desktop_src, lambda x: check_t24_wiring(app_src, session_src, x, amf_src)),
        ("t24_amf_bitrate_failure_ignored",
         amf_src.replace(
             'if (res != AMF_OK) RC_LOGW("AMF: bitrate property update failed (%d)", int(res));',
             "(void)res;", 1),
         amf_src, lambda x: check_t24_wiring(app_src, session_src, desktop_src, x)),
        ("t24_mf_probe_labels_miss_as_mf",
         mf_src.replace(
             "if (!(caps.h264 || caps.hevc || caps.av1)) return false;\n    caps.backend = \"mf\";",
             "caps.backend = \"mf\";", 1),
         mf_src, lambda x: check_p1_encoder_config(encoder_h_src, encoder_cpp_src, nvenc_src, config_src, x, amf_src)),
        ("r34_dll_nvenc_bare_loadlibrary",
         nvenc_src.replace(
             "            l.module = LoadLibraryExW(L\"nvEncodeAPI64.dll\", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);",
             "            l.module = LoadLibraryW(L\"nvEncodeAPI64.dll\");", 1),
         nvenc_src, lambda x: check_dll_search_hardening(x, amf_src, streamer_main_src)),
        ("r34_dll_amf_bare_loadlibrary",
         amf_src.replace(
             "            l.module = LoadLibraryExW(AMF_DLL_NAME, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);",
             "            l.module = LoadLibraryW(AMF_DLL_NAME);", 1),
         amf_src, lambda x: check_dll_search_hardening(nvenc_src, x, streamer_main_src)),
        ("r34_dll_main_no_default_dirs",
         streamer_main_src.replace("    SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);\n", "", 1),
         streamer_main_src, lambda x: check_dll_search_hardening(nvenc_src, amf_src, x)),
        ("rs05_amf_h264_vbr_forced_back_to_cbr",
         amf_src.replace(
             "m_cappedVbr ? AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_PEAK_CONSTRAINED_VBR",
             "true ? AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CBR : AMF_VIDEO_ENCODER_RATE_CONTROL_METHOD_CBR", 1),
         amf_src, lambda x: check_amf_capped_vbr(x, encoder_h_src)),
        ("rs05_amf_cbr_fallback_retry_removed",
         amf_src.replace("if (res != AMF_OK && m_cappedVbr) {", "if (false) {", 1),
         amf_src, lambda x: check_amf_capped_vbr(x, encoder_h_src)),
        ("rs05_amf_dynamic_bitrate_ignores_peak_ceiling",
         amf_src.replace(
             "const int64_t peakBps = m_cappedVbr ? amfRate.peakBps : amfRate.targetBps;",
             "const int64_t peakBps = bps;", 1),
         amf_src, lambda x: check_amf_capped_vbr(x, encoder_h_src)),
        ("rs05_amf_derive_ignores_capped_vbr_flag",
         encoder_h_src.replace("c.cappedVbr ? (c.vbrAveragePercent", "false ? (c.vbrAveragePercent", 1),
         encoder_h_src, lambda x: check_amf_capped_vbr(amf_src, x)),
        ("v241_wait_motion_budget_guard_removed",
         vr_src.replace("    if (budgetMs <= 0.0) return;\n", "", 1), vr_src, mwb(0)),
        ("v241_wait_motion_job_preemption_removed",
         vr_src.replace("m_jobSinceNs.load(std::memory_order_relaxed) != 0", "false"),
         vr_src, mwb(0)),
        ("v241_publish_job_no_cv_wakeup",
         vr_src.replace(
             "            m_jobReady.notify_one();\n"
             "            if (m_motionWaiters.load(std::memory_order_acquire) > 0) {\n"
             "                std::lock_guard lock(m_motionSyncMutex);\n"
             "                m_motionSyncCv.notify_all();\n"
             "            }\n",
             "            m_jobReady.notify_one();\n", 1),
         vr_src, mwb(0)),
        ("v241_idle_gate_default_reverted",
         vr_src.replace('const bool on = !EnvDisabledByZero("RINCAST_MOTION_IDLE_GATE");',
                        'const bool on = false;', 1), vr_src, mwb(0)),
        ("v241_early_handoff_default_reverted",
         vr_src.replace('const bool on = !EnvDisabledByZero("RINCAST_EARLY_JOB_HANDOFF");',
                        'const bool on = false;', 1), vr_src, mwb(0)),
        ("v241_tonemap_peak_ratio_removed",
         color_convert_src.replace("c *= target / peak;", "c = c;", 1), color_convert_src, mwb(2)),
        ("v241_amd_chroma_shift_removed",
         color_convert_src.replace("if (extraParams.y > 0.5) uv.x -= 0.5 * invSize.x;", "", 1),
         color_convert_src, mwb(2)),
        ("v241_color_cb_not_dynamic",
         color_convert_src.replace("bd.Usage = D3D11_USAGE_DYNAMIC;", "bd.Usage = D3D11_USAGE_IMMUTABLE;", 1),
         color_convert_src, mwb(2)),
        ("v241_dither_phase_not_shared_atomic",
         color_convert_src.replace("std::atomic<uint32_t> g_ditherPhase{0};", "uint32_t g_ditherPhase = 0;", 1),
         color_convert_src, mwb(2)),
        ("v241_amd_chroma_vendor_gate_removed",
         vr_src.replace("m_bridge->VendorId() == 0x1002", "false", 1), vr_src, mwb(0)),
        ("v241_desktop_amd_chroma_vendor_gate_removed",
         desktop_src.replace("gpu.vendorId == 0x1002", "false", 1), desktop_src, mwb(3)),
        ("v241_hold_timer_arm_removed",
         vr_src.replace("m_holdTimer.ArmRelativeNs(waitNs - 300'000)", "false", 1), vr_src, mwb(0)),
        ("v241_driver_timer_not_thread_local",
         driver_src.replace("static thread_local rc::HighResTimer timer;",
                            "static rc::HighResTimer timer;", 1), driver_src, mwb(4)),
        ("v241_budget_job_pending_zero_removed",
         motion_h_src.replace("if (jobPending) return 0.0;", "if (false) return 0.0;", 1),
         motion_h_src, mwb(6)),
        ("v241_saccade_gate_direction_threshold_removed",
         fovea_h_src.replace("cosDir >= 0.7f", "cosDir >= -1.0f", 1), fovea_h_src, mwb(7)),
        ("v241_place_fovea_confirm_target_disconnected",
         vr_src.replace("m_saccadeGate[eye].Confirm(rawSaccade, target[0], target[1],",
                        "m_saccadeGate[eye].Confirm(rawSaccade, 0.0f, target[1],", 1), vr_src, mwb(0)),
    ]

    for label, mutated, original, fn in mutations:
        if mutated == original:
            print(f"FAIL: mutation '{label}' did not modify source (stale needle)")
            return 1
        if fn(mutated):
            print(f"FAIL: mutation '{label}' was not rejected")
            return 1

    print(
        f"PASS: PC runtime contracts ({len(checks)} groups: shutdown, HandleHello, desktop caps/input, "
        f"VideoSender, VrStream, DesktopStream, NVENC/AMF/MF/Foveator/Capture/Audio, Setup) enforced; "
        f"{len(mutations)} regressions rejected"
    )
    print("Scope: static source contract only; D3D11, NVENC/AMF/MFT and WASAPI were not executed")
    return 0


if __name__ == "__main__":
    sys.exit(main())

