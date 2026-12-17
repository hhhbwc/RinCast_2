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
VR_STREAM = resolve_repo_file("pc/streamer/src/stream/vr_stream.cpp")
DESKTOP_STREAM = resolve_repo_file("pc/streamer/src/stream/desktop_stream.cpp")
NVENC = resolve_repo_file("pc/streamer/src/encode/nvenc_encoder.cpp")
AMF = resolve_repo_file("pc/streamer/src/encode/amf_encoder.cpp")
MF = resolve_repo_file("pc/streamer/src/encode/mf_encoder.cpp")
FOVEATOR = resolve_repo_file("pc/streamer/src/stream/foveator.cpp")
DESKTOP_CAPTURE = resolve_repo_file(
    "pc/streamer/src/capture/desktop_capture.cpp",
    "pc/streamer/src/stream/desktop_capture.cpp",
    "pc/streamer/src/desktop/desktop_capture.cpp",
)
REMOTE_DESKTOP_CAPTURE = resolve_repo_file("pc/streamer/src/capture/remote_desktop_capture.cpp")
AUDIO = resolve_repo_file("pc/streamer/src/audio/audio.cpp")
DRIVER = resolve_repo_file("pc/driver-openvr/src/driver.cpp")
VIDEO_TRANSPORT = resolve_repo_file("shared/src/video_transport.cpp")
SETUP = resolve_repo_file("pc/installer/setup/setup.cpp")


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
    fn = compact(extract_function(server_src, "void StreamServer::HandleHello("))
    prev_move = fn.find("autoprevious=std::move(m_session);")
    prev_close = fn.find('previous->Close("replaced");')
    prev_ended = fn.find('App::Get().OnSessionEnded(previous.get(),"replaced");')
    running_guard = fn.find("if(!m_running){lock.unlock();return;}")
    publish = fn.find("m_session=session;")
    return (
        prev_move >= 0
        and prev_close > prev_move
        and prev_ended > prev_close
        and running_guard > prev_ended
        and publish > running_guard
    )


def check_client_session_desktop_guards(session_src: str) -> bool:
    stop_fn = compact(extract_function(session_src, "void ClientSession::StopDesktop()"))
    start_fn = compact(extract_function(session_src, "void ClientSession::StartDesktop("))
    return (
        "input::ReleaseAll();" in stop_fn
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


def check_video_sender_guards(sender_src: str) -> bool:
    set_profile = compact(extract_function(sender_src, "void VideoSender::SetProfile("))
    start_at = compact(extract_function(sender_src, "void VideoSender::StartAt("))
    send_fn = compact(extract_function(sender_src, "bool VideoSender::Send("))
    on_fb = compact(extract_function(sender_src, "void VideoSender::OnFeedback("))
    send_call_pos = send_fn.find("constsize_tsent=m_packetizer.SendFrame(")
    drop_guard_pos = send_fn.find("if(sent==0){")
    commit_pos = send_fn.find("m_frameIndex=nextIndex;")
    return (
        "std::lock_guardlock(m_guardMutex);" in set_profile
        and "std::lock_guardlock(m_guardMutex);" in start_at
        and "std::lock_guardguardLock(m_guardMutex);" in send_fn
        and "std::lock_guardguardLock(m_guardMutex);" in on_fb
        and "PaceWireRateKbps(paceBase,CurrentFecPercent(),measuredOverhead)" in send_fn
        and "if(m_baseFecPercent>=0&&(measured||total>0||fb.framesLost>0))" in on_fb
        and send_call_pos >= 0
        and drop_guard_pos > send_call_pos
        and commit_pos > drop_guard_pos
        and "m_keyframeRequested=true;" in send_fn[drop_guard_pos:commit_pos]
        and "returnfalse;" in send_fn[drop_guard_pos:commit_pos]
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
        "m_staleFlush.chainBroken=true;m_sender.RequestKeyframe();if(send.frame.keyframe)m_sender.NotifyOversizeKeyframe();continue;}"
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
        and "motionPending%u,boundaryDebt%.1fms" in flow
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
    wants_pos = run_fn.find("constboolwanted=m_sender.WantsFrame();")
    pace_pos = run_fn.find("if(!wanted&&t-lastSent<interval)continue;")
    err_branch = compact(extract_function(
        extract_function(desktop_src, "void DesktopStream::Run()"),
        "if (result == DesktopCapture::Result::Lost || result == DesktopCapture::Result::Error)",
    ))
    return (
        "m_config.width=AlignEvenDimension(m_config.width);" in ctor
        and "m_config.height=AlignEvenDimension(m_config.height);" in ctor
        and wants_pos >= 0
        and pace_pos > wants_pos
        and "if(!device||FAILED(device->GetDeviceRemovedReason()))" in err_branch
        and "if(!m_sender.Send(out,&meta,sizeof(meta),0,rc::NsToMs(encEnd-encStart),recovery)){if(out.keyframe)encoder->OnOversizeKeyframe();}" in run_fn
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
    code = compact(driver_src)
    return "m_ctx->Flush();if(dstMutex)dstMutex->ReleaseSync(0);if(syncMutex)syncMutex->ReleaseSync(0);" in code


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
        and "burstSpreadNs>0&&sent>0&&(sent%24)==0" in send_fn[parity_group_pos:parity_pos]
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
        and paint_fn.count('AddButton(L"Cancel",0,left,Close);') >= 2
        and 'AddButton(g.updating?L"Update":L"Install",1,right,StartWork);' in paint_fn
        and 'AddButton(L"Remove",2,right,StartWork);' in paint_fn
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


def main() -> int:
    app_src = APP.read_text(encoding="utf-8")
    server_src = STREAM_SERVER.read_text(encoding="utf-8")
    session_src = CLIENT_SESSION.read_text(encoding="utf-8")
    sender_src = VIDEO_SENDER.read_text(encoding="utf-8")
    vr_src = VR_STREAM.read_text(encoding="utf-8")
    desktop_src = DESKTOP_STREAM.read_text(encoding="utf-8")
    nvenc_src = NVENC.read_text(encoding="utf-8")
    amf_src = AMF.read_text(encoding="utf-8")
    mf_src = MF.read_text(encoding="utf-8")
    foveator_src = FOVEATOR.read_text(encoding="utf-8")
    capture_src = DESKTOP_CAPTURE.read_text(encoding="utf-8")
    remote_capture_src = REMOTE_DESKTOP_CAPTURE.read_text(encoding="utf-8")
    audio_src = AUDIO.read_text(encoding="utf-8")
    driver_src = DRIVER.read_text(encoding="utf-8")
    transport_src = VIDEO_TRANSPORT.read_text(encoding="utf-8")
    setup_src = SETUP.read_text(encoding="utf-8")

    checks = [
        ("app_shutdown_order", check_app_shutdown_order(app_src)),
        ("stream_server_handle_hello", check_stream_server_handle_hello(server_src)),
        ("client_session_desktop_guards", check_client_session_desktop_guards(session_src)),
        ("client_session_vr_decode_hold_reset", check_client_session_vr_decode_hold_reset(session_src)),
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
        ("desktop_capture_shutdown", check_desktop_capture_shutdown(capture_src)),
        ("remote_desktop_capture_cancel_guard", check_remote_desktop_capture_cancel_guard(remote_capture_src)),
        ("pc_audio_guards", check_pc_audio_guards(audio_src)),
        ("driver_flush_order", check_driver_flush_order(driver_src)),
        ("driver_hand_render_model", check_driver_hand_render_model(driver_src)),
        ("video_transport_burst_spread", check_video_transport_burst_spread(transport_src)),
        ("video_transport_boundary_debt", check_video_transport_boundary_debt(transport_src)),
        ("setup_message_loop", check_setup_message_loop(setup_src)),
        ("setup_button_and_close_paths", check_setup_button_and_close_paths(setup_src)),
        ("setup_cli_pack_extract", check_setup_cli_pack_extract(setup_src)),
    ]
    for name, ok in checks:
        if not ok:
            print(f"FAIL: PC runtime contract '{name}' failed")
            return 1

    # Negative-mutation self-tests proving every check catches a reverted fix.
    mutations = [
        ("app_shutdown:swap_order",
         app_src.replace("m_server.Stop();\n    m_bridge.Stop();", "m_bridge.Stop();\n    m_server.Stop();", 1),
         app_src, check_app_shutdown_order),
        ("stream_server:publish_before_teardown",
         server_src.replace('previous->Close("replaced");', "", 1),
         server_src, check_stream_server_handle_hello),
        ("stream_server:drop_running_guard",
         server_src.replace("if (!m_running) {\n        lock.unlock();\n        return;\n    }", "", 1),
         server_src, check_stream_server_handle_hello),
        ("client_session:drop_release_all",
         session_src.replace("RC_LOGI(\"Desktop: stopped %zu monitor stream(s)\", old.size());\n        input::ReleaseAll();",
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
         sender_src.replace("std::lock_guard guardLock(m_guardMutex);\n        res = m_guard.Update(",
                            "res = m_guard.Update(", 1),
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
         sender_src.replace("if (sent == 0) {\n        if (!m_stopping.load(std::memory_order_relaxed)) {\n            const bool socketRefused = m_packetizer.SendFailures() != refusedBefore;\n            if (!socketRefused) m_keyframeRequested = true;",
                            "if (sent == 0) {\n        if (false) {\n            const bool socketRefused = true;\n            if (!socketRefused) m_keyframeRequested = false;", 1),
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
        ("vr_stream:drop_motion_pressure_gate",
         vr_src.replace("if (converted && motionReady && !skipMotionForPressure && !skipMotionForIdle && !skipMotionForStride) {",
                        "if (converted && motionReady) {", 1),
         vr_src, check_vr_stream_run_guards),
        ("vr_stream:drop_gpu_pressure_helper",
         vr_src.replace("ShouldSkipMotionForGpuPressure(", "SkipDisabled(", 1),
         vr_src, check_vr_stream_run_guards),
        ("desktop_stream:drop_oversize_keyframe_notify",
         desktop_src.replace("if (out.keyframe) encoder->OnOversizeKeyframe();", "", 1),
         desktop_src, check_desktop_stream_guards),
        ("nvenc:treat_non_idr_i_as_keyframe",
         nvenc_src.replace("(m_config.codec == rc::VideoCodec::AV1)\n                                           ? isIntra\n                                           : (lock.pictureType == NV_ENC_PIC_TYPE_IDR);",
                           "isIntra;", 1),
         nvenc_src, check_nvenc_guards),
        ("nvenc:drop_idr_qp_boost",
         nvenc_src.replace("if (out.data.size() > 2'600'000u)", "if (false)", 1),
         nvenc_src, check_nvenc_guards),
        ("driver:flush_after_dst_release_sync",
         driver_src.replace("m_ctx->Flush();\n        if (dstMutex) dstMutex->ReleaseSync(0);",
                            "if (dstMutex) dstMutex->ReleaseSync(0);\n        m_ctx->Flush();", 1),
         driver_src, check_driver_flush_order),
        ("driver:hand_render_model_mismatch",
         driver_src.replace('"{rincast}rincast_hand"', '"{rincast}missing_hand_model"', 1),
         driver_src, check_driver_hand_render_model),
        ("video_transport:drop_parity_burst_spread",
         transport_src.replace("} else if (burstSpreadNs > 0 && sent > 0 && (sent % 24) == 0 && totalDatagrams > 0) {\n                        const int64_t batchDueNs =",
                               "} else if (false) {\n                        const int64_t batchDueNs =", 1),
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
         setup_src.replace('AddButton(L"Cancel", 0, left, Close);', "", 1),
         setup_src, check_setup_button_and_close_paths),
        ("setup:drop_primary_update_button",
         setup_src.replace('AddButton(g.updating ? L"Update" : L"Install", 1, right, StartWork);', "", 1),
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

