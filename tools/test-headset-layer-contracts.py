"""Static source contracts for headset OpenXR layer submission, stats overlay
exclusivity, VR swapchain flush-before-release, and external CAS Y clamping.
"""
from pathlib import Path
import re
import sys

REPO = Path(__file__).resolve().parent.parent
APP = REPO / "headset/app/src/main/cpp/app/app.cpp"
SCREENS = REPO / "headset/app/src/main/cpp/app/screens.cpp"
UI = REPO / "headset/app/src/main/cpp/ui/ui.cpp"
WINDOW = REPO / "headset/app/src/main/cpp/ui/window.cpp"
SCENE = REPO / "headset/app/src/main/cpp/gfx/scene.cpp"
SKY = REPO / "headset/app/src/main/cpp/gfx/sky.cpp"
XR = REPO / "headset/app/src/main/cpp/xr/xr_context.cpp"
XR_INPUT = REPO / "headset/app/src/main/cpp/xr/xr_input.cpp"
XR_LOADER = REPO / "headset/app/src/main/cpp/xr/xr_loader.cpp"
PICO_HEADSET = REPO / "headset/app/src/main/cpp/headsets/pico/pico_headset.cpp"
STREAM_CLIENT = REPO / "headset/app/src/main/cpp/net/stream_client.cpp"
CLOUD = REPO / "headset/app/src/main/cpp/net/cloud.cpp"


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


def check_vr_layer_tracking(app_src: str) -> bool:
    code = compact(app_src)
    build_layers = compact(extract_function(app_src, "void App::BuildLayers("))
    create_vr = compact(extract_function(app_src, "void App::CreateVrSwapchain("))
    return (
        "compositeVrInEye" not in code
        and "m_uiLayerActive" not in code
        and "m_mode==Mode::Vr&&m_vrHasFrame&&m_vrSwapchain.handle&&!m_vrSwapchain.imageAcquired" in build_layers
        and "m_mode==Mode::Vr&&m_vrHasFrame&&VrSwapchainReady()&&!VrSwapchainAcquired()" in build_layers
        and "v.subImage.swapchain=m_vrEyeSwapchains[eye].handle;v.subImage.imageRect.offset={0,0};" in build_layers
        and "m_xr.MaxSwapchainWidth()" in create_vr
        and "m_xr.MaxSwapchainHeight()" in create_vr
        and "constboolsplitEyes=fullW>int(maxSingleW);" in create_vr
        and "if(eyeW>int(maxSingleW))" in create_vr
        and "if(eyeH>int(maxSingleH))" in create_vr
    )


def check_vr_flush_before_release(app_src: str) -> bool:
    latch = compact(extract_function(app_src, "void App::LatchVideo("))
    gen = compact(extract_function(app_src, "void App::GenerateFrame("))
    stats_fn = compact(extract_function(app_src, "void App::UpdateStatsLayer("))
    pattern = "glBindFramebuffer(GL_FRAMEBUFFER,0);glFlush();"
    latch_split_rel = latch.find("m_xr.ReleaseImage(m_vrEyeSwapchains[eye])")
    latch_split_idx = latch.find(pattern)
    latch_single_rel = latch.find("m_xr.ReleaseImage(m_vrSwapchain)")
    latch_single_idx = latch.rfind(pattern, 0, latch_single_rel) if latch_single_rel > 0 else -1
    gen_split_rel = gen.find("m_xr.ReleaseImage(m_vrEyeSwapchains[eye])")
    gen_split_idx = gen.find(pattern)
    gen_single_rel = gen.find("m_xr.ReleaseImage(m_vrSwapchain)")
    gen_single_idx = gen.rfind(pattern, 0, gen_single_rel) if gen_single_rel > 0 else -1
    stats_idx = stats_fn.find(pattern)
    stats_rel = stats_fn.rfind("m_xr.ReleaseImage(m_statsLayer)")
    return (
        latch_split_idx >= 0 and latch_split_rel > latch_split_idx
        and latch_single_idx > latch_split_rel and latch_single_rel > latch_single_idx
        and gen_split_idx >= 0 and gen_split_rel > gen_split_idx
        and gen_single_idx > gen_split_rel and gen_single_rel > gen_single_idx
        and stats_idx >= 0 and stats_rel > stats_idx
        and "if(m_statsLayer.imageAcquired&&!m_xr.ReleaseImage(m_statsLayer))" in stats_fn
    )


def check_vr_gpu_sync_before_release(app_src: str) -> bool:
    latch = compact(extract_function(app_src, "void App::LatchVideo("))
    gen = compact(extract_function(app_src, "void App::GenerateFrame("))
    sync = compact(extract_function(app_src, "void App::SyncGpuBeforeRelease("))
    fence = compact(extract_function(app_src, "static GLsync MakeReleaseFence("))
    if "glFenceSync(GL_SYNC_GPU_COMMANDS_COMPLETE,0)" not in fence:
        return False
    if "glClientWaitSync(" not in sync:
        return False
    for fn in (latch, gen):
        if "MakeReleaseFence()" not in fn:
            return False
        for rel in ("m_xr.ReleaseImage(m_vrEyeSwapchains[eye])", "m_xr.ReleaseImage(m_vrSwapchain)"):
            rel_idx = fn.find(rel)
            if rel_idx < 0:
                return False
            sync_idx = fn.rfind("SyncGpuBeforeRelease(", 0, rel_idx)
            flush_idx = fn.rfind("glFlush();", 0, rel_idx)
            if sync_idx < 0 or flush_idx < 0 or sync_idx < flush_idx:
                return False
    return True


def check_motion_metadata_bytes(app_src: str) -> bool:
    read_motion = compact(extract_function(app_src, "void App::ReadMotion("))
    if "m_motionMetadataBytes=metadata.size();" in read_motion:
        return False
    return (
        "constsize_tbase=sizeof(rc::VrFrameMetadata)+(m_vrFoveated?sizeof(rc::VrFoveationMetadata):0);" in read_motion
        and "m_motionMetadataBytes=metadata.size()>base?metadata.size()-base:0;" in read_motion
    )


def check_stats_canvas_exclusivity(app_src: str, window_src: str) -> bool:
    frame_fn = compact(extract_function(app_src, "void App::Frame("))
    update_ui = compact(extract_function(app_src, "void App::UpdateUiLayers("))
    build_layers = compact(extract_function(app_src, "void App::BuildLayers("))
    draw = compact(extract_function(window_src, "void WindowManager::Draw("))
    return (
        "constboolvrClearStats=m_mode==Mode::Vr&&m_vrHasFrame&&m_warp<=0.001f&&!anyNonLayerWindow;" in frame_fn
        and "if(!w||w->removed||w->canvasLayer||(!w->visible&&w->appear<0.01f))" in update_ui
        and "if(m_statsLayerActive&&m_statsLayer.handle&&!m_statsLayer.imageAcquired)" in build_layers
        and "if(w->canvasLayer)continue;" in draw
    )


def check_cas_ext_y_clamp(scene_src: str) -> bool:
    cas = compact(extract_function(scene_src, "vec3 ApplyCasExt("))
    blit = compact(extract_function(scene_src, "void SceneRenderer::BlitExternal("))
    return (
        "vec2cropMin=crop.xy+vec2(eye*0.5,0.0)*crop.zw;" in cas
        and "vec2cropMax=cropMin+vec2(0.5,1.0)*crop.zw;" in cas
        and "floatyMin=crop.y+halfTexel.y;" in cas
        and "floatyMax=crop.y+crop.w-halfTexel.y;" in cas
        and "vec2lo=vec2(min(eyeMin,eyeMid),min(yMin,yMid));" in cas
        and "vec2hi=vec2(max(eyeMax,eyeMid),max(yMax,yMid));" in cas
        and "glDisable(GL_DEPTH_TEST);DiscardTarget();" in blit
    )


def check_sky_and_fov_hygiene(app_src: str, sky_src: str, xr_src: str) -> bool:
    draw_warp = compact(extract_function(sky_src, "void SkyRenderer::DrawWarp("))
    end_frame = compact(extract_function(xr_src, "void XrContext::EndFrame("))
    app_code = compact(app_src)
    return (
        "if(m_ring.Id()){m_ring.Use();" in draw_warp
        and "std::fabs(double(f.angleLeft))*kRad,std::fabs(double(f.angleRight))*kRad,"
            "std::fabs(double(f.angleUp))*kRad,std::fabs(double(f.angleDown))*kRad" in app_code
        and "if(m_maxLayerCount>0&&layers.size()>m_maxLayerCount)" in end_frame
        and "layers.resize(m_maxLayerCount);" in end_frame
    )


def check_ui_below_eye_projection(app_src: str, xr_src: str) -> bool:
    update_ui = compact(extract_function(app_src, "void App::UpdateUiLayers("))
    render_eyes = compact(extract_function(app_src, "void App::RenderEyes("))
    end_frame = compact(extract_function(xr_src, "void XrContext::EndFrame("))
    # Interactive UI quad layers must stay in underlays (w.layerOverlay = false) so the
    # eye projection layer's controller beam and aiming dot composite on top of VR menus.
    no_vr_overlay = (
        "w.layerOverlay=(m_mode==Mode::Vr)" not in update_ui
        and "w.layerOverlay=true" not in update_ui
        and update_ui.count("w.layerOverlay=false;") >= 3
    )
    has_pointer_in_eye = "m_scene.Beam(" in render_eyes and "m_scene.Dot(" in render_eyes
    u_pos = end_frame.find("layers.insert(layers.end(),underlays.begin(),underlays.end());")
    p_pos = end_frame.find("if(projectionReady)layers.push_back(reinterpret_cast<constXrCompositionLayerBaseHeader*>(&proj));")
    if p_pos < 0:
        p_pos = end_frame.find("if(projectionReady)layers.push_back(reinterpret_cast<XrCompositionLayerBaseHeader*>(&proj));")
    o_pos = end_frame.find("layers.insert(layers.end(),overlays.begin(),overlays.end());")
    valid_order = u_pos >= 0 and p_pos > u_pos and o_pos > p_pos
    return no_vr_overlay and has_pointer_in_eye and valid_order


def check_curved_ui_cylinder_layer(app_src: str) -> bool:
    update_ui = compact(extract_function(app_src, "void App::UpdateUiLayers("))
    build_layers = compact(extract_function(app_src, "void App::BuildLayers("))
    frame_fn = compact(extract_function(app_src, "void App::Frame("))
    return (
        "(w.curveRadius==0||m_xr.CylinderLayers())" in update_ui
        and "(w->curveRadius==0||m_xr.CylinderLayers())" in frame_fn
        and "if(w->curveRadius>0){XrCompositionLayerCylinderKHRc{XR_TYPE_COMPOSITION_LAYER_CYLINDER_KHR};" in build_layers
        and "c.layerFlags=XR_COMPOSITION_LAYER_BLEND_TEXTURE_SOURCE_ALPHA_BIT;" in build_layers
    )


def check_stats_mode_persistence(app_src: str) -> bool:
    enter_mode = compact(extract_function(app_src, "void App::EnterMode("))
    vr_idx = enter_mode.find("caseMode::Vr:")
    desktop_idx = enter_mode.find("caseMode::Desktop:")
    if vr_idx < 0 or desktop_idx < 0:
        return False
    vr_branch = enter_mode[vr_idx:]
    desktop_branch = enter_mode[desktop_idx:enter_mode.find("caseMode::LaunchingVr:")]
    return (
        'if(m_settings.showStats)ToggleWindow("stats",true);' in vr_branch
        and 'ToggleWindow("stats",true);' in desktop_branch
    )


def check_desktop_monitor_relayout(app_src: str) -> bool:
    cfg = compact(extract_function(app_src, "void App::ConfigureDesktopStreams("))
    layout = compact(extract_function(app_src, "void App::LayoutMonitors("))
    app_code = compact(app_src)
    return (
        "ShouldRelayoutMonitors(m_monitorsLaidOut," in cfg
        and "LayoutMonitors(relayout);" in cfg
        and "ComputeMonitorArcYawDeg(widths,distance,gapM);" in layout
        and "ResolveMonitorArcOverlap(yaws,widths,dists,0.10f,anchorIdx,heights,yCenters)" in app_code
    )


def check_ui_overlap_guards(screens_src: str, ui_src: str) -> bool:
    vr_overlay = compact(extract_function(screens_src, "void BuildVrOverlay("))
    btn = compact(extract_function(ui_src, "bool Ui::Button("))
    begin_scroll = compact(extract_function(ui_src, "float Ui::BeginScroll("))
    end_scroll = compact(extract_function(ui_src, "void Ui::EndScroll("))
    ctrl = compact(extract_function(screens_src, "void PageControllers("))
    env = compact(extract_function(screens_src, "bool PageEnvironment("))
    help_fn = compact(extract_function(screens_src, "void PageHelp("))
    return (
        "if(sum>avail)" in vr_overlay
        and "constfloatmaxTextW=std::max(0.f,br.w-16.f-(icon?iconSize+gap:0.f));" in btn
        and "constfloatbarX=r.Right()+12.f;" in begin_scroll
        and "m_scrollBarDrag=key;" in begin_scroll
        and "m_r.RectFill(" not in begin_scroll
        and "m_r.RectFill(sb.thumb,thumbColor,3.f);" in end_scroll
        and 'ui.BeginScroll("controllers",' in ctrl
        and 'ui.BeginScroll("environment",' in env
        and 'ui.BeginScroll("help",' in help_fn
    )


def check_desktop_mouse_and_secondary_aim(app_src: str) -> bool:
    app_code = compact(app_src)
    render_eyes = compact(extract_function(app_src, "void App::RenderEyes("))
    return (
        "rv::ApplyDesktopClickStabilizer(st,m_rays[mouseHand].triggerPressed,m_rays[mouseHand].triggerDown,dt," in app_code
        and "constboolsecondaryOnMonitor=onMonitor&&m_mode==Mode::Desktop&&h!=m_lastMouseHand;" in render_eyes
        and "if(secondaryOnMonitor){" in render_eyes
    )


def check_lifecycle_and_safety_guards(app_src: str, ui_src: str, window_src: str, scene_src: str, xr_src: str) -> bool:
    xr_shutdown = compact(extract_function(xr_src, "void XrContext::Shutdown("))
    scene_shutdown = compact(extract_function(scene_src, "void SceneRenderer::Shutdown("))
    build_layers = compact(extract_function(app_src, "void App::BuildLayers("))
    update_stats = compact(extract_function(app_src, "void App::UpdateStatsLayer("))
    ui_begin = compact(extract_function(ui_src, "void Ui::Begin("))
    ui_end_scroll = compact(extract_function(ui_src, "void Ui::EndScroll("))
    wm_update = compact(extract_function(window_src, "void WindowManager::Update("))
    return (
        "m_appSpace=XR_NULL_HANDLE;" in xr_shutdown
        and "m_session=XR_NULL_HANDLE;" in xr_shutdown
        and "m_instance=XR_NULL_HANDLE;" in xr_shutdown
        and "m_display=EGL_NO_DISPLAY;" in xr_shutdown
        and "if(m_gsrFbo){glDeleteFramebuffers(1,&m_gsrFbo);m_gsrFbo=0;}" in scene_shutdown
        and "if(m_gsrTexture){glDeleteTextures(1,&m_gsrTexture);m_gsrTexture=0;}" in scene_shutdown
        and "if(m_motionTexture){glDeleteTextures(1,&m_motionTexture);m_motionTexture=0;}" in scene_shutdown
        and "constPosehead=SanitizePose(" in build_layers
        and build_layers.count("c.centralAngle=std::clamp(w->widthM/w->curveRadius,0.01f,2.f*kPi-0.01f);") >= 2
        and "if(!active||!stats){" in update_stats
        and "m_clipStack.clear();m_scrollOffset.clear();m_scrollBars.clear();" in ui_begin
        and "if(!m_clipStack.empty())m_clipStack.pop_back();" in ui_end_scroll
        and "if(!m_scrollOffset.empty())m_scrollOffset.pop_back();" in ui_end_scroll
        and wm_update.count("if(t>0.f){") >= 2
        and "p.pos={-1e6f,-1e6f};" in wm_update
    )


def check_cross_device_xr_compat(app_src: str, xr_src: str) -> bool:
    build_layers = compact(extract_function(app_src, "void App::BuildLayers("))
    read_gaze = compact(extract_function(app_src, "bool App::ReadGaze("))
    create_session = compact(extract_function(xr_src, "bool XrContext::CreateSession("))
    end_frame = compact(extract_function(xr_src, "void XrContext::EndFrame("))
    return (
        build_layers.count("(w->curveRadius>0&&!m_xr.CylinderLayers())") >= 2
        and "if(m_headset->GazeSupported(m_xr)&&m_headset->ReadGaze(m_xr,time,out))returntrue;" in read_gaze
        and "SelectColorSwapchainFormat(" in create_session
        and "SelectEnvironmentBlendMode(" in create_session
        and ":m_defaultBlendMode;" in end_frame
    )


def check_ui_scroll_thumb_clamp(ui_src: str) -> bool:
    begin_scroll = compact(extract_function(ui_src, "float Ui::BeginScroll("))
    return "constfloatbarH=std::min(r.h,std::max(40.f,r.h*r.h/contentHeight));" in begin_scroll


def check_xr_input_hand_vs_controller_and_aim_fallback(xr_input_src: str) -> bool:
    update_ht = compact(extract_function(xr_input_src, "void XrInput::UpdateHandTracking("))
    return (
        "std::find(m_handProfiles.begin(),m_handProfiles.end(),activeProfile.interactionProfile)!=m_handProfiles.end()" in update_ht
        and "constboolisControllerProfile=!isHandProfile&&" in update_ht
        and "std::find(m_controllerProfiles.begin(),m_controllerProfiles.end(),activeProfile.interactionProfile)!=m_controllerProfiles.end()" in update_ht
        and "(isControllerProfile&&m_hands[i].active&&" in update_ht
        and "if(isHandProfile&&(m_legacyPicoSkippedExtHand||!m_aimPoseActive[i]))h.aimValid=false;" in update_ht
        and "if(!h.aimValid){" in update_ht
        and "joints[XR_HAND_JOINT_PALM_EXT]" in update_ht
        and "joints[XR_HAND_JOINT_INDEX_PROXIMAL_EXT]" in update_ht
        and "h.aim=aimPose;h.aimValid=true;" in update_ht
    )


def check_codec_fallback_preserved_on_non_codec_settings(app_src: str) -> bool:
    fn = compact(extract_function(app_src, "void App::ApplyStreamSettings("))
    return (
        'if(previousSnapshot.value("codec",std::string())!=m_settings.codec||'
        'previousSnapshot.value("tenBit",false)!=m_settings.tenBit){'
        "m_runtimeCodecFallback.clear();m_decoderFailStreak.clear();}"
        in fn
    )


def check_pico_desktop_input_and_ray_hardening(
    app_src: str, xr_src: str, xr_input_src: str, scene_src: str, pico_headset_src: str
) -> bool:
    xr_init = compact(extract_function(xr_input_src, "bool XrInput::Init("))
    xr_update = compact(extract_function(xr_input_src, "void XrInput::Update("))
    xr_locate = compact(extract_function(xr_input_src, "void XrInput::Locate("))
    xr_ht = compact(extract_function(xr_input_src, "void XrInput::UpdateHandTracking("))
    xr_poll = compact(extract_function(xr_src, "bool XrContext::PollEvents("))
    xr_res = compact(extract_function(xr_src, "const char* XrResultString("))
    app_input = compact(extract_function(app_src, "void App::UpdateInput("))
    beam_fn = compact(extract_function(scene_src, "void SceneRenderer::Beam("))
    dot_fn = compact(extract_function(scene_src, "void SceneRenderer::Dot("))
    pico_ctrls = compact(extract_function(pico_headset_src, "std::vector<ControllerProfile> Controllers()"))
    return (
        "if(XR_SUCCEEDED(simpleRes)){m_controllerProfiles.push_back(simplePath);}" in xr_init
        and "constboollegacyPicoLoader=" in xr_init
        and "if(XR_FAILED(aimSpaceRes))" in xr_init
        and "if(XR_FAILED(gripSpaceRes))" in xr_init
        and "constXrResultsyncRes=xrSyncActions(s,&si);" in xr_update
        and "gi.action=m_gripPose;" in xr_update
        and "h.active=aimPoseActive||gripPoseActive;" in xr_update
        and "if(!h.aimValid&&h.gripValid){h.aim=h.grip;h.aimValid=true;}" in xr_locate
        and "constboolexplicitControllerProfile=haveProfile&&activeProfile.interactionProfile!=XR_NULL_PATH&&isControllerProfile;" in xr_ht
        and "(explicitControllerProfile&&!m_simultaneous&&(m_hands[i].active||m_hands[i].aimValid||m_hands[i].gripValid))" in xr_ht
        and "m_hands[i].thumbstickClick||" in xr_ht
        and "m_hands[i].touchTrigger||" in xr_ht
        and "constPose&motionPose=m_hands[i].gripValid?m_hands[i].grip:m_hands[i].aim;" in xr_ht
        and "caseXR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED:" in xr_poll
        and 'caseXR_SESSION_NOT_FOCUSED:return"XR_SESSION_NOT_FOCUSED";' in xr_res
        and "if(!std::isfinite(smooth.x)||!std::isfinite(smooth.y)||!std::isfinite(smooth.z))smooth=target;" in app_input
        and 'if(hit.window->id.rfind("monitor-",0)!=0)return;' in app_input
        and "glDisable(GL_CULL_FACE);glEnable(GL_DEPTH_TEST);glDepthFunc(GL_LEQUAL);" in beam_fn
        and "glDisable(GL_CULL_FACE);glEnable(GL_DEPTH_TEST);glDepthFunc(GL_LEQUAL);" in dot_fn
        and '{"/interaction_profiles/oculus/touch_controller",nullptr,false,true}' in pico_ctrls
    )


def check_pico_ultra_loader_exclusion(xr_loader_src: str) -> bool:
    fn = compact(extract_function(xr_loader_src, "bool UsePicoLoader()"))
    return (
        'if(eq(model,"PICO4Ultra")||eq(product,"PICO4Ultra")||eq(model,"A9210")||eq(product,"A9210"))returnfalse;'
        in fn
    )


def check_stream_client_and_cloud_guards(stream_client_src: str, cloud_src: str) -> bool:
    run_fn = extract_function(stream_client_src, "void StreamClient::Run(")
    burst_loop = compact(extract_function(run_fn, "for (int burst = 0;"))
    run_compact = compact(run_fn)
    reset_stream = compact(extract_function(stream_client_src, "void StreamClient::ResetStream("))
    cloud_run = compact(extract_function(cloud_src, "void Cloud::Run()"))
    return (
        "constexprintkMaxBurst=64;" in run_compact
        and "m_socket.RecvFrom(buf,sizeof(buf),from,burst==0?2:0)" in burst_loop
        and "c->HandleDatagram(buf,size_t(n),from);" in burst_loop
        and "m_peers" not in burst_loop
        and "m_feedbackNow=true;" in reset_stream
        and "if(m_state==SignInState::SignedIn)m_pcs=std::move(pcs);" in cloud_run
    )


def main() -> int:
    app_src = APP.read_text(encoding="utf-8")
    screens_src = SCREENS.read_text(encoding="utf-8")
    ui_src = UI.read_text(encoding="utf-8")
    window_src = WINDOW.read_text(encoding="utf-8")
    scene_src = SCENE.read_text(encoding="utf-8")
    sky_src = SKY.read_text(encoding="utf-8")
    xr_src = XR.read_text(encoding="utf-8")
    xr_input_src = XR_INPUT.read_text(encoding="utf-8")
    xr_loader_src = XR_LOADER.read_text(encoding="utf-8")
    pico_headset_src = PICO_HEADSET.read_text(encoding="utf-8")
    stream_client_src = STREAM_CLIENT.read_text(encoding="utf-8")
    cloud_src = CLOUD.read_text(encoding="utf-8")

    checks = [
        ("vr_layer_tracking", check_vr_layer_tracking(app_src)),
        ("vr_flush_before_release", check_vr_flush_before_release(app_src)),
        ("vr_gpu_sync_before_release", check_vr_gpu_sync_before_release(app_src)),
        ("motion_metadata_bytes", check_motion_metadata_bytes(app_src)),
        ("stats_canvas_exclusivity", check_stats_canvas_exclusivity(app_src, window_src)),
        ("cas_ext_y_clamp", check_cas_ext_y_clamp(scene_src)),
        ("sky_and_fov_hygiene", check_sky_and_fov_hygiene(app_src, sky_src, xr_src)),
        ("ui_below_eye_projection", check_ui_below_eye_projection(app_src, xr_src)),
        ("curved_ui_cylinder_layer", check_curved_ui_cylinder_layer(app_src)),
        ("stats_mode_persistence", check_stats_mode_persistence(app_src)),
        ("desktop_monitor_relayout", check_desktop_monitor_relayout(app_src)),
        ("ui_overlap_guards", check_ui_overlap_guards(screens_src, ui_src)),
        ("ui_scroll_thumb_clamp", check_ui_scroll_thumb_clamp(ui_src)),
        ("desktop_mouse_and_secondary_aim", check_desktop_mouse_and_secondary_aim(app_src)),
        ("lifecycle_and_safety_guards", check_lifecycle_and_safety_guards(app_src, ui_src, window_src, scene_src, xr_src)),
        ("cross_device_xr_compat", check_cross_device_xr_compat(app_src, xr_src)),
        ("xr_input_hand_vs_controller_and_aim_fallback", check_xr_input_hand_vs_controller_and_aim_fallback(xr_input_src)),
        ("codec_fallback_preserved_on_non_codec_settings", check_codec_fallback_preserved_on_non_codec_settings(app_src)),
        ("pico_desktop_input_and_ray_hardening", check_pico_desktop_input_and_ray_hardening(app_src, xr_src, xr_input_src, scene_src, pico_headset_src)),
        ("pico_ultra_loader_exclusion", check_pico_ultra_loader_exclusion(xr_loader_src)),
        ("stream_client_and_cloud_guards", check_stream_client_and_cloud_guards(stream_client_src, cloud_src)),
    ]
    for name, ok in checks:
        if not ok:
            print(f"FAIL: headset layer contract '{name}' failed")
            return 1

    # Negative mutation checks to verify regressions are caught.
    mutations = [
        ("vr_layer_tracking", check_vr_layer_tracking(
            app_src.replace("!m_vrSwapchain.imageAcquired)", "!m_vrSwapchain.imageAcquired && !m_uiLayerActive)", 1)
        )),
        ("vr_flush_before_release:latch", check_vr_flush_before_release(
            app_src.replace("glBindFramebuffer(GL_FRAMEBUFFER, 0);\n            glFlush();", "", 1)
        )),
        ("vr_flush_before_release:gen", check_vr_flush_before_release(
            app_src.replace("glBindFramebuffer(GL_FRAMEBUFFER, 0);\n    glFlush();", "", 1)
        )),
        ("vr_gpu_sync_before_release:gen", check_vr_gpu_sync_before_release(
            app_src.replace("        SyncGpuBeforeRelease(eyeFence, 2);\n", "", 1)
        )),
        ("vr_gpu_sync_before_release:latch", check_vr_gpu_sync_before_release(
            app_src.replace("            SyncGpuBeforeRelease(&fence, 1);\n", "", 1)
        )),
        ("motion_metadata_bytes:whole_buffer", check_motion_metadata_bytes(
            app_src.replace(
                "    const size_t base = sizeof(rc::VrFrameMetadata) + (m_vrFoveated ? sizeof(rc::VrFoveationMetadata) : 0);\n"
                "    m_motionMetadataBytes = metadata.size() > base ? metadata.size() - base : 0;\n",
                "    m_motionMetadataBytes = metadata.size();\n", 1)
        )),
        ("stats_canvas_exclusivity:draw", check_stats_canvas_exclusivity(
            app_src, window_src.replace("if (w->canvasLayer) continue;", "", 1)
        )),
        ("stats_canvas_exclusivity:cleanup", check_stats_canvas_exclusivity(
            app_src.replace("w->removed || w->canvasLayer ||", "w->removed ||", 1), window_src
        )),
        ("cas_ext_y_clamp:cropMax", check_cas_ext_y_clamp(
            scene_src.replace("vec2(0.5, 1.0) * crop.zw", "0.5 * crop.zw", 1)
        )),
        ("cas_ext_y_clamp:halfTexel", check_cas_ext_y_clamp(
            scene_src.replace("crop.y + crop.w - halfTexel.y", "crop.y + crop.w", 1)
        )),
        ("cas_ext_y_clamp:discard", check_cas_ext_y_clamp(
            scene_src.replace("glDisable(GL_DEPTH_TEST);\n    DiscardTarget();",
                              "glDisable(GL_DEPTH_TEST);\n    if (u0 == 0) DiscardTarget();", 1)
        )),
        ("sky_and_fov_hygiene:ring", check_sky_and_fov_hygiene(
            app_src, sky_src.replace("if (m_ring.Id()) {", "{", 1), xr_src
        )),
        ("sky_and_fov_hygiene:fov", check_sky_and_fov_hygiene(
            app_src.replace("std::fabs(double(f.angleLeft)) * kRad", "std::fabs(double(f.angleLeft))", 1), sky_src, xr_src
        )),
        ("sky_and_fov_hygiene:maxLayers", check_sky_and_fov_hygiene(
            app_src, sky_src, xr_src.replace("layers.resize(m_maxLayerCount);", "", 1)
        )),
        ("ui_below_eye_projection:vrOverlay", check_ui_below_eye_projection(
            app_src.replace("w.layerOverlay = false;", "w.layerOverlay = (m_mode == Mode::Vr);", 2), xr_src
        )),
        ("curved_ui_cylinder_layer:gate", check_curved_ui_cylinder_layer(
            app_src.replace("(w.curveRadius == 0 || m_xr.CylinderLayers())", "w.curveRadius == 0", 1)
        )),
        ("stats_mode_persistence:vr", check_stats_mode_persistence(
            app_src.replace('if (m_settings.showStats) ToggleWindow("stats", true);', "", 1)
        )),
        ("desktop_monitor_relayout:gate", check_desktop_monitor_relayout(
            app_src.replace("LayoutMonitors(relayout);", "LayoutMonitors(!m_monitorsLaidOut);", 1)
        )),
        ("ui_overlap_guards:vrOverlay", check_ui_overlap_guards(
            screens_src.replace("if (sum > avail)", "if (false)", 1), ui_src
        )),
        ("ui_overlap_guards:scrollbar", check_ui_overlap_guards(
            screens_src, ui_src.replace("const float barX = r.Right() + 12.f;", "const float barX = r.Right() - 8.f;", 1)
        )),
        ("desktop_mouse_and_secondary_aim:click", check_desktop_mouse_and_secondary_aim(
            app_src.replace("rv::ApplyDesktopClickStabilizer(", "/*removed*/(", 1)
        )),
        ("desktop_mouse_and_secondary_aim:secondaryDot", check_desktop_mouse_and_secondary_aim(
            app_src.replace("if (secondaryOnMonitor) {", "if (false) {", 1)
        )),
        ("lifecycle_and_safety_guards:xrShutdown", check_lifecycle_and_safety_guards(
            app_src, ui_src, window_src, scene_src, xr_src.replace("m_session = XR_NULL_HANDLE;", "", 1)
        )),
        ("lifecycle_and_safety_guards:sceneShutdown", check_lifecycle_and_safety_guards(
            app_src, ui_src, window_src, scene_src.replace("glDeleteTextures(1, &m_gsrTexture);", "", 1), xr_src
        )),
        ("lifecycle_and_safety_guards:monitorCylinder", check_lifecycle_and_safety_guards(
            app_src.replace("c.centralAngle = std::clamp(w->widthM / w->curveRadius, 0.01f, 2.f * kPi - 0.01f);",
                            "c.centralAngle = w->widthM / w->curveRadius;", 1),
            ui_src, window_src, scene_src, xr_src
        )),
        ("lifecycle_and_safety_guards:windowBehindPlane", check_lifecycle_and_safety_guards(
            app_src, ui_src, window_src.replace("if (t > 0.f) {", "if (true) {", 1), scene_src, xr_src
        )),
        ("cross_device_xr_compat:cylinderGuard", check_cross_device_xr_compat(
            app_src.replace("(w->curveRadius > 0 && !m_xr.CylinderLayers())", "false", 1), xr_src
        )),
        ("cross_device_xr_compat:blendMode", check_cross_device_xr_compat(
            app_src, xr_src.replace(": m_defaultBlendMode;", ": XR_ENVIRONMENT_BLEND_MODE_OPAQUE;", 1)
        )),
        ("ui_scroll_thumb_clamp:minRh", check_ui_scroll_thumb_clamp(
            ui_src.replace("std::min(r.h, std::max(40.f, r.h * r.h / contentHeight))",
                           "std::max(40.f, r.h * r.h / contentHeight)", 1)
        )),
        ("xr_input:handProfilesDistinction", check_xr_input_hand_vs_controller_and_aim_fallback(
            xr_input_src.replace("const bool isControllerProfile =\n            !isHandProfile &&",
                                 "const bool isControllerProfile =", 1)
        )),
        ("xr_input:controllerBusyGate", check_xr_input_hand_vs_controller_and_aim_fallback(
            xr_input_src.replace("(isControllerProfile && m_hands[i].active &&",
                                 "(m_hands[i].active &&", 1)
        )),
        ("xr_input:aimFallback", check_xr_input_hand_vs_controller_and_aim_fallback(
            xr_input_src.replace("h.aim = aimPose;\n                    h.aimValid = true;", "", 1)
        )),
        ("xr_input:handAimPoseOverwritten", check_xr_input_hand_vs_controller_and_aim_fallback(
            xr_input_src.replace(
                "if (isHandProfile && (m_legacyPicoSkippedExtHand || !m_aimPoseActive[i])) h.aimValid = false;",
                "if (isHandProfile) h.aimValid = false;",
                1,
            )
        )),
        ("codec_fallback_preserved:unconditionalClear", check_codec_fallback_preserved_on_non_codec_settings(
            app_src.replace(
                'if (previousSnapshot.value("codec", std::string()) != m_settings.codec ||\n'
                '        previousSnapshot.value("tenBit", false) != m_settings.tenBit) {\n'
                '        m_runtimeCodecFallback.clear();\n'
                '        m_decoderFailStreak.clear();\n'
                '    }',
                "m_runtimeCodecFallback.clear();\n    m_decoderFailStreak.clear();",
                1,
            )
        )),
        ("pico_desktop_input:simpleControllerProfile", check_pico_desktop_input_and_ray_hardening(
            app_src, xr_src,
            xr_input_src.replace("if (XR_SUCCEEDED(simpleRes)) {\n        m_controllerProfiles.push_back(simplePath);\n    }", "", 1),
            scene_src, pico_headset_src
        )),
        ("pico_desktop_input:explicitCtrlNoHijack", check_pico_desktop_input_and_ray_hardening(
            app_src, xr_src,
            xr_input_src.replace("(explicitControllerProfile && !m_simultaneous &&", "(false && !m_simultaneous &&", 1),
            scene_src, pico_headset_src
        )),
        ("pico_desktop_input:gripToAimFallback", check_pico_desktop_input_and_ray_hardening(
            app_src, xr_src,
            xr_input_src.replace("if (!h.aimValid && h.gripValid) {\n            h.aim = h.grip;\n            h.aimValid = true;\n        }", "", 1),
            scene_src, pico_headset_src
        )),
        ("pico_desktop_input:gripPoseActive", check_pico_desktop_input_and_ray_hardening(
            app_src, xr_src,
            xr_input_src.replace("h.active = aimPoseActive || gripPoseActive;", "h.active = aimPoseActive;", 1),
            scene_src, pico_headset_src
        )),
        ("pico_desktop_input:profileChangedEvent", check_pico_desktop_input_and_ray_hardening(
            app_src,
            xr_src.replace("case XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED:", "case XR_TYPE_UNKNOWN:", 1),
            xr_input_src, scene_src, pico_headset_src
        )),
        ("pico_desktop_input:smoothDirFiniteGuard", check_pico_desktop_input_and_ray_hardening(
            app_src.replace("if (!std::isfinite(smooth.x) || !std::isfinite(smooth.y) || !std::isfinite(smooth.z)) smooth = target;", "", 1),
            xr_src, xr_input_src, scene_src, pico_headset_src
        )),
        ("pico_desktop_input:beamCullDepthGuard", check_pico_desktop_input_and_ray_hardening(
            app_src, xr_src, xr_input_src,
            scene_src.replace("glDisable(GL_CULL_FACE);\n    glEnable(GL_DEPTH_TEST);\n    glDepthFunc(GL_LEQUAL);", "", 1),
            pico_headset_src
        )),
        ("pico_desktop_input:touchThumbrestFalse", check_pico_desktop_input_and_ray_hardening(
            app_src, xr_src, xr_input_src, scene_src,
            pico_headset_src.replace('{"/interaction_profiles/oculus/touch_controller", nullptr, false, true}',
                                     '{"/interaction_profiles/oculus/touch_controller", nullptr, true, true}', 1)
        )),
        ("pico_ultra_loader_exclusion:model", check_pico_ultra_loader_exclusion(
            xr_loader_src.replace('eq(model, "PICO 4 Ultra") || ', "", 1)
        )),
        ("pico_ultra_loader_exclusion:A9210", check_pico_ultra_loader_exclusion(
            xr_loader_src.replace(' || eq(model, "A9210") || eq(product, "A9210")', "", 1)
        )),
        ("stream_client:burstDrain", check_stream_client_and_cloud_guards(
            stream_client_src.replace("burst == 0 ? 2 : 0", "2", 1), cloud_src
        )),
        ("stream_client:perPacketPeersCopy", check_stream_client_and_cloud_guards(
            stream_client_src.replace("c->HandleDatagram(buf, size_t(n), from);",
                                      "auto peersCopy = m_peers; c->HandleDatagram(buf, size_t(n), from);", 1),
            cloud_src
        )),
        ("stream_client:resetStreamFeedback", check_stream_client_and_cloud_guards(
            stream_client_src.replace(
                "m_streams.erase(streamId);\n    m_pendingKeyframe[streamId] = true;\n    m_feedbackNow = true;",
                "m_streams.erase(streamId);\n    m_pendingKeyframe[streamId] = true;",
                1,
            ),
            cloud_src
        )),
        ("cloud:signedInGuard", check_stream_client_and_cloud_guards(
            stream_client_src,
            cloud_src.replace("if (m_state == SignInState::SignedIn) m_pcs = std::move(pcs);",
                              "m_pcs = std::move(pcs);", 1)
        )),
    ]
    for name, still_passed in mutations:
        if still_passed:
            print(f"FAIL: mutation '{name}' was not rejected")
            return 1

    print(
        f"PASS: headset layer, flush-before-release, stats exclusivity, curved UI cylinder, mode stats persistence, "
        f"monitor relayout, UI overlap & scrollbar clamp, desktop mouse click stabilizer & secondary aim, "
        f"XrInput hand/controller & aim fallback, PICO 4 Ultra loader exclusion, StreamClient/Cloud guards, "
        f"and cross-device XR contracts enforced; {len(mutations)} regressions rejected"
    )
    print("Scope: source contract only; OpenXR runtime and Adreno GPU execution were not run")
    return 0


if __name__ == "__main__":
    sys.exit(main())
