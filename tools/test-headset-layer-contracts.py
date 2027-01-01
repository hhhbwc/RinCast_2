"""Static source contracts for headset OpenXR layer submission, stats overlay
exclusivity, VR swapchain flush-before-release, and external CAS Y clamping.
"""
from pathlib import Path
import re
import sys

REPO = Path(__file__).resolve().parent.parent
APP = REPO / "headset/app/src/main/cpp/app/app.cpp"
APP_H = REPO / "headset/app/src/main/cpp/app/app.h"
RECONNECT_POLICY = REPO / "headset/app/src/main/cpp/app/reconnect_policy.h"
BG_SLEEP = REPO / "headset/app/src/main/cpp/app/background_sleep_logic.h"
SCREENS = REPO / "headset/app/src/main/cpp/app/screens.cpp"
UI = REPO / "headset/app/src/main/cpp/ui/ui.cpp"
WINDOW = REPO / "headset/app/src/main/cpp/ui/window.cpp"
SCENE = REPO / "headset/app/src/main/cpp/gfx/scene.cpp"
SKY = REPO / "headset/app/src/main/cpp/gfx/sky.cpp"
XR = REPO / "headset/app/src/main/cpp/xr/xr_context.cpp"
XR_INPUT = REPO / "headset/app/src/main/cpp/xr/xr_input.cpp"
HAND_SWITCH_POLICY = REPO / "headset/app/src/main/cpp/xr/hand_switch_policy.h"
XR_LOADER = REPO / "headset/app/src/main/cpp/xr/xr_loader.cpp"
PICO_HEADSET = REPO / "headset/app/src/main/cpp/headsets/pico/pico_headset.cpp"
STREAM_CLIENT = REPO / "headset/app/src/main/cpp/net/stream_client.cpp"
CLOUD = REPO / "headset/app/src/main/cpp/net/cloud.cpp"
KEYBOARD = REPO / "headset/app/src/main/cpp/keyboard/keyboard.cpp"
KB_LAYOUT = REPO / "headset/app/src/main/cpp/keyboard/kb_layout.cpp"
KEYBOARD_LOGIC = REPO / "headset/app/src/main/cpp/keyboard/keyboard_logic.h"
KB_SOUND = REPO / "headset/app/src/main/cpp/keyboard/kb_sound.cpp"
CHARSET = REPO / "headset/app/src/main/assets/ui/charset.txt"
UI_RENDERER = REPO / "headset/app/src/main/cpp/gfx/ui_renderer.cpp"
TEXT_WRAP = REPO / "headset/app/src/main/cpp/gfx/text_wrap_logic.h"
WINDOW_HIT = REPO / "headset/app/src/main/cpp/ui/window_hit_logic.h"
STRINGS = REPO / "headset/app/src/main/cpp/app/strings.cpp"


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


VR_FLUSH_PATTERN = "glBindFramebuffer(GL_FRAMEBUFFER,0);glFlush();"
# Every expression that hands a VR swapchain image back to the compositor. `[prev]` is the
# partial-acquire rollback: those images were never drawn into, and it is listed anyway so the
# rule is uniform and a future site cannot hide behind an unlisted shape.
VR_RELEASE_TOKENS = (
    "m_xr.ReleaseImage(m_vrEyeSwapchains[eye])",
    "m_xr.ReleaseImage(m_vrEyeSwapchains[prev])",
    "m_xr.ReleaseImage(m_vrSwapchain)",
)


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


def vr_release_sites(code: str) -> list:
    """Every VR swapchain hand-back in a compacted function body, in program order."""
    sites = []
    for token in VR_RELEASE_TOKENS:
        pos = code.find(token)
        while pos >= 0:
            sites.append(pos)
            pos = code.find(token, pos + 1)
    return sorted(sites)


def every_vr_release_flushed(code: str, require_fence_sync: bool) -> bool:
    # Per-site on purpose. The old form anchored on the FIRST release of each shape, so a new
    # hand-back added above it (the R32-era stale-image reclaim loops did exactly that) was
    # invisible: the anchor moved to a site that had no flush or fence in front of it, and the
    # real draw-then-release site was never looked at again. Each hand-back now has to carry its
    # own submit - and its own fence wait, since R32 D - in the window after the previous one.
    previous = 0
    for pos in vr_release_sites(code):
        window = code[previous:pos]
        flush = window.rfind(VR_FLUSH_PATTERN)
        if flush < 0:
            return False
        if require_fence_sync:
            # The fence may be taken before the submit (the split-eye path fences each eye as it
            # draws) or after it; what is not allowed is a hand-back whose window has no fence at
            # all, or a wait that comes before the flush instead of after it.
            synced = window.rfind("SyncGpuBeforeRelease(", flush)
            if synced < flush or "MakeReleaseFence()" not in window:
                return False
        previous = pos
    return True


def check_vr_flush_before_release(app_src: str) -> bool:
    latch = compact(extract_function(app_src, "void App::LatchVideo("))
    gen = compact(extract_function(app_src, "void App::GenerateFrame("))
    stats_fn = compact(extract_function(app_src, "void App::UpdateStatsLayer("))
    if not (every_vr_release_flushed(latch, False) and every_vr_release_flushed(gen, False)):
        return False
    # Both paths must exist in both functions, and the split-eye hand-backs must precede the
    # single-swapchain one: the branches are exclusive, so an inverted layout means a path lost
    # its release rather than that the order changed.
    if not (latch and gen and vr_release_sites(latch) and vr_release_sites(gen)):
        return False
    if "m_xr.ReleaseImage(m_vrSwapchain)" not in latch or "m_xr.ReleaseImage(m_vrEyeSwapchains[eye])" not in gen:
        return False
    if latch.find("m_xr.ReleaseImage(m_vrEyeSwapchains[eye])") >= latch.find("m_xr.ReleaseImage(m_vrSwapchain)"):
        return False
    if gen.find("m_xr.ReleaseImage(m_vrEyeSwapchains[eye])") >= gen.find("m_xr.ReleaseImage(m_vrSwapchain)"):
        return False
    # The stats layer is not a VR eye image: it keeps its own flush-only discipline (no fence).
    stats_idx = stats_fn.find(VR_FLUSH_PATTERN)
    stats_rel = stats_fn.rfind("m_xr.ReleaseImage(m_statsLayer)")
    return (
        stats_idx >= 0 and stats_rel > stats_idx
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
    # glFlush only promises the draws were issued; the compositor may only get an image whose
    # draws completed. Fence creation and the wait must sit in front of EVERY hand-back.
    return (every_vr_release_flushed(latch, True) and every_vr_release_flushed(gen, True))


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
        and "if(!w||w->removed||w->canvasLayer||!w->visible)" in update_ui
        and "Blit2DAlpha" not in update_ui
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


def check_removed_desktop_stream_drops_state(app_src: str, stream_client_src: str, window_src: str, ui_src: str) -> bool:
    cfg = compact(extract_function(app_src, "void App::ConfigureDesktopStreams("))
    drop = compact(extract_function(stream_client_src, "void StreamClient::DropStream("))
    purge = compact(extract_function(window_src, "void WindowManager::PurgeRemoved("))
    drop_scope = compact(extract_function(ui_src, "void Ui::DropScope("))
    return (
        "m_decoderRetryNs.erase(id);" in cfg
        and "m_decoderFailStreak.erase(id);" in cfg
        and "m_monitorFresh.erase(id);" in cfg
        and "m_client.DropStream(id);" in cfg
        and "m_pendingKeyframe.erase(streamId);" in drop
        and "m_ui->DropScope((*it)->id);" in purge
        and "m_anim.erase(scope);" in drop_scope
        and "m_scroll.erase(scope);" in drop_scope
    )


def check_desktop_monitor_relayout(app_src: str) -> bool:
    cfg = compact(extract_function(app_src, "void App::ConfigureDesktopStreams("))
    layout = compact(extract_function(app_src, "void App::LayoutMonitors("))
    app_code = compact(app_src)
    return (
        "ShouldRelayoutMonitors(m_monitorsLaidOut," in cfg
        and "LayoutMonitors(relayout);" in cfg
        and "ComputeMonitorArcYawDeg(widths,distance,gapM,true,primaryIndex);" in layout
        and "ResolveMonitorArcOverlap(yaws,widths,dists,0.10f,anchorIdx,heights,yCenters)" in app_code
    )


def check_desktop_mixed_layout_overlap_guard(app_src: str) -> bool:
    layout = compact(extract_function(app_src, "void App::LayoutMonitors("))
    gate = "if(remembered>0&&remembered<order.size()){"
    start = layout.find(gate)
    if start < 0:
        return False
    block = layout[start:]
    move_idx = block.find("if(movedScreens>0){")
    capture_stmt = (
        "if(!m_desktopStreams.empty())"
        "m_settings.desktopLayouts=CaptureDesktopWindowLayouts(m_windows,m_desktopStreams,m_head);"
    )
    return (
        "if(mons.size()>=2&&lockedMons>0&&lockedMons<mons.size()){" in block
        and "layHeights.push_back(e.w->HeightM()/e.dist);" in block
        and "layYCenters.push_back(e.heightOff/e.dist);" in block
        and "layLocked.push_back(e.fromMemory);" in block
        and "ResolveMonitorArcOverlap(layYaws,layWidths,layDists,0.10f,anchorIdx,layHeights,layYCenters,true,layLocked)" in block
        and "if(mons[i].fromMemory)continue;" in block
        and move_idx >= 0
        and capture_stmt in block[move_idx:]
        and "SaveSettings();" in block[move_idx:]
    )


def check_desktop_menu_stack_and_layout_persist(app_src: str) -> bool:
    home = compact(extract_function(app_src, "Pose ComputeHomePose("))
    enter_mode = compact(extract_function(app_src, "void App::EnterMode("))
    build_layers = compact(extract_function(app_src, "void App::BuildLayers("))
    desktop_idx = enter_mode.find("caseMode::Desktop:")
    launch_idx = enter_mode.find("caseMode::LaunchingVr:")
    desktop_branch = enter_mode[desktop_idx:launch_idx] if desktop_idx >= 0 and launch_idx > desktop_idx else ""
    monitor_pass = build_layers.find("if(m_mode==Mode::Desktop){for(Window*w:m_windows.DrawOrder()){")
    ui_pass = build_layers.find("for(Window*w:m_windows.DrawOrder()){if(w->kind!=WindowKind::Ui)continue;")
    return (
        "PanelDistanceInFrontOfMonitor(menuDist,nearestMonitorFront,0.25f)" in home
        and "std::max(0.85f,nearestMonitorFront-0.25f)" not in home
        and 'make("dock"' not in compact(app_src)
        and 'ToggleWindow("dock",true);' not in desktop_branch
        and monitor_pass >= 0
        and ui_pass > monitor_pass
    )


def check_desktop_controls_hide_until_pointed(app_src: str) -> bool:
    update = compact(extract_function(app_src, "void App::UpdateInput("))
    cfg = compact(extract_function(app_src, "void App::ConfigureDesktopStreams("))
    return (
        "w->showChrome=false;" in cfg
        and "UpdateDesktopDockReveal(dt);" not in update
        and 'make("dock"' not in compact(app_src)
        and "if(m_handState[h].menu)screens::ToggleMenu(*this);" in update
        and "m_handState[h].menuHeld>=0.6f" in update
    )


def check_keyboard_remembers_pose(app_src: str) -> bool:
    toggle = compact(extract_function(app_src, "void App::ToggleWindow(const std::string& id, bool show)"))
    restore = compact(extract_function(app_src, "void App::PlaceOrRestoreKeyboard("))
    save = compact(extract_function(app_src, "void App::SaveKeyboardPose("))
    recenter = compact(extract_function(app_src, "void App::Recenter("))
    update = compact(extract_function(app_src, "void App::UpdateInput("))
    return (
        "PlaceOrRestoreKeyboard(w);" in toggle
        and 'id=="keyboard"&&wasVisible&&!show' in toggle
        and "SaveKeyboardPose();" in toggle
        and "m_settings.keyboardPoseSaved&&anchor" in restore
        and "keyboard->pose=anchor->pose*local;" in restore
        and "PlaceKeyboard();" in restore
        and "anchor->pose.Inverse()*kb->pose" in save
        and "PlaceOrRestoreKeyboard(kb);" in recenter
        and 'prevDragged->id=="keyboard")SaveKeyboardPose();' in update
    )


def check_desktop_recenter_keeps_arrangement(app_src: str) -> bool:
    recenter = compact(extract_function(app_src, "void App::Recenter("))
    frame = compact(extract_function(app_src, "void App::UpdateInput("))
    toggle = compact(extract_function(app_src, "void App::ToggleWindow(const std::string& id, bool show)"))
    return (
        "Desktoprecenter:keptarrangement" in recenter
        and "constPoseanchorPose=anchor->pose;" in recenter
        and "if(!w||!w->visible||m_mode!=Mode::Desktop)continue;" in recenter
        and "elseif(m_mode==Mode::Desktop){LayoutMonitors(true);}" in recenter
        and "LayoutMonitors(true);" in recenter
        and recenter.find("Desktoprecenter:keptarrangement") < recenter.find("LayoutMonitors(true);")
        and "BeginDesktopDragLink(nowDragged);" in frame
        and "ApplyDesktopDragLink(nowDragged);" in frame
        and "(void)anchor;" in compact(extract_function(app_src, "void App::BeginDesktopDragLink("))
        and 'constbooltransient=id=="home"||id=="keyboard"||id=="vr-overlay"||id=="notices"||id=="launch";' in toggle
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


def check_ray_emphasis_and_instant_menu_visibility(app_src: str, window_src: str) -> bool:
    render_eyes = compact(extract_function(app_src, "void App::RenderEyes("))
    wm_update = compact(extract_function(window_src, "void WindowManager::Update("))
    wm_sort = compact(extract_function(window_src, "void WindowManager::SortForDrawing("))
    wm_draw = compact(extract_function(window_src, "void WindowManager::Draw("))
    return (
        "constfloatbeamScale=std::clamp(len/1.4f,0.85f,1.75f);" in render_eyes
        and "constfloatbeamW=(secondaryOnMonitor?0.0062f:0.0050f)*beamScale;" in render_eyes
        and "m_scene.Beam(from,end,beamW*2.6f,glowStart,glowEnd);" in render_eyes
        and "m_scene.Beam(from,end,beamW,start,tip);" in render_eyes
        and "elseif(onMonitor){" in render_eyes
        and "constfloataimScale=std::clamp(hit.distance/1.3f,0.85f,1.9f)*(press>0.f?1.22f:1.f);" in render_eyes
        and "m_scene.Dot(hit.point,hit.normal,0.0135f*aimScale,Color(0.20f,0.80f,1.0f,0.92f));" in render_eyes
        and "m_scene.Dot(hit.point,hit.normal,0.0062f*aimScale,Color(1.0f,1.0f,1.0f,1.0f));" in render_eyes
        and "m_scene.Dot(hit.point,hit.normal,0.0088f*aimScale,Color(0.20f,0.80f,1.0f,0.72f));" in render_eyes
        and "m_scene.Dot(hit.point,hit.normal,0.0048f*aimScale,Color(1.0f,1.0f,1.0f,1.0f));" in render_eyes
        and "for(auto&w:m_windows)w->appear=w->visible?1.f:0.f;" in wm_update
        and "Damp(w->appear" not in wm_update
        and "return!w||w->removed||!w->visible||w->appear<=0.01f;" in wm_sort
        and "if(!w->removed&&w->visible&&w->appear>0.01f&&" in wm_sort
        and "0.94f+0.06f*w->appear" not in wm_draw
    )


def check_keyboard_advanced_side_alignment(kb_layout_src: str) -> bool:
    advanced = compact(extract_function(kb_layout_src, "std::vector<Row> Data::AdvancedRows("))
    return (
        'nav("PrtSc","prtsc"),nav("ScrLk","scrlk"),nav("Pause","pause"),gap(),Spacer(4.0f)' in advanced
        and "Spacer(4.5f)" not in advanced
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


def check_xr_input_hand_vs_controller_and_aim_fallback(xr_input_src: str, hand_switch_src: str) -> bool:
    update_ht = compact(extract_function(xr_input_src, "void XrInput::UpdateHandTracking("))
    is_ctrl_busy = compact(extract_function(hand_switch_src, ") const {\n        const bool activeControllerPose"))
    evaluate = compact(extract_function(hand_switch_src, ") {\n        // 1. Track"))
    return (
        "std::find(m_handProfiles.begin(),m_handProfiles.end(),activeProfile.interactionProfile)!=m_handProfiles.end()" in update_ht
        and "constboolisControllerProfile=!isHandProfile&&" in update_ht
        and "(!haveProfile||activeProfile.interactionProfile!=XR_NULL_PATH);" in update_ht
        and "sample.isControllerProfile=isControllerProfile;" in update_ht
        and "sample.poseActiveOrValid=m_hands[i].active||m_hands[i].aimValid||m_hands[i].gripValid;" in update_ht
        and "if(m_handSwitch[i].IsControllerBusy(sample)){" in update_ht
        and "constboolactiveControllerPose=s.isControllerProfile&&s.poseActiveOrValid;" in is_ctrl_busy
        and "(activeControllerPose&&(s.controllerInput||recentControllerActivity))" in is_ctrl_busy
        and "constboolactiveControllerPose=s.isControllerProfile&&s.poseActiveOrValid;" in evaluate
        and "(activeControllerPose&&(s.controllerInput||recentControllerActivity))" in evaluate
        and "if(isHandProfile&&(m_legacyPicoSkippedExtHand||!m_aimPoseActive[i]))h.aimValid=false;" in update_ht
        # The derived aim must be gated on live joint data: a failed locate leaves `joints`
        # untouched, and a pointing ray built from it is a fabricated aim. (xr_input.cpp now
        # caches joints only when jointsActive, so the fallback asks for the same flag.)
        and "if(!h.aimValid&&jointsActive){" in update_ht
        and "joints[XR_HAND_JOINT_PALM_EXT]" in update_ht
        and "joints[XR_HAND_JOINT_INDEX_PROXIMAL_EXT]" in update_ht
        and "h.aim=aimPose;h.aimValid=true;" in update_ht
    )


def check_codec_fallback_preserved_on_non_codec_settings(app_src: str) -> bool:
    fn = compact(extract_function(app_src, "void App::ApplyStreamSettings("))
    # The lock guard is scoped to the codec-fallback clear only; the network send must stay
    # outside it so a blocked control write cannot stall the decoder thread.
    locked_clear_then_send = (
        '{std::lock_guardlock(m_decoderMutex);'
        'if(previousSnapshot.value("codec",std::string())!=m_settings.codec||'
        'previousSnapshot.value("tenBit",false)!=m_settings.tenBit){'
        'm_runtimeCodecFallback.clear();m_decoderFailStreak.clear();}}'
        'm_displayHzForPc=0;m_displayOffSince=-1;'
        'if(m_client.GetState()==StreamClient::State::Connected)'
        'm_client.SendControl(SettingsUpdateForPc());'
    )
    return locked_clear_then_send in fn


def check_pico_desktop_input_and_ray_hardening(
    app_src: str, xr_src: str, xr_input_src: str, hand_switch_src: str, scene_src: str, pico_headset_src: str
) -> bool:
    xr_init = compact(extract_function(xr_input_src, "bool XrInput::Init("))
    xr_update = compact(extract_function(xr_input_src, "void XrInput::Update("))
    xr_locate = compact(extract_function(xr_input_src, "void XrInput::Locate("))
    xr_ht = compact(extract_function(xr_input_src, "void XrInput::UpdateHandTracking("))
    is_ctrl_busy = compact(extract_function(hand_switch_src, ") const {\n        const bool activeControllerPose"))
    evaluate = compact(extract_function(hand_switch_src, ") {\n        // 1. Track"))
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
        and "sample.explicitControllerProfile=explicitControllerProfile;" in xr_ht
        and "sample.simultaneous=m_simultaneous;" in xr_ht
        and "(s.explicitControllerProfile&&!s.simultaneous&&(s.poseActiveOrValid||s.controllerInput))" in is_ctrl_busy
        and "(s.explicitControllerProfile&&!s.simultaneous&&(s.poseActiveOrValid||s.controllerInput))" in evaluate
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
    disc_run = compact(extract_function(stream_client_src, "void Discovery::Run()"))
    disconnect_fn = compact(extract_function(stream_client_src, "void StreamClient::Disconnect()"))
    connect_fn = compact(extract_function(stream_client_src, "void StreamClient::Connect("))
    send_ctrl = compact(extract_function(stream_client_src, "void StreamClient::SendControl("))
    on_packet = compact(extract_function(stream_client_src, "void StreamClient::OnPacket("))
    poll_timeouts = compact(extract_function(stream_client_src, "bool StreamClient::PollReassemblyTimeouts("))
    reset_stream = compact(extract_function(stream_client_src, "void StreamClient::ResetStream("))
    quantiles_ex = compact(extract_function(stream_client_src, "StreamClient::DecodeQuantiles StreamClient::PeekDecodeQuantiles("))
    send_fb_raw = extract_function(stream_client_src, "void StreamClient::SendFeedback(")
    send_fb_lock_pos = send_fb_raw.find("std::lock_guard lock(m_streamsMutex);")
    send_fb_lock_open = send_fb_raw.rfind("{", 0, send_fb_lock_pos) if send_fb_lock_pos >= 0 else -1
    send_fb_lock_raw = extract_function(send_fb_raw[send_fb_lock_open:], "{") if send_fb_lock_open >= 0 else ""
    send_fb_locked = compact(send_fb_lock_raw)
    send_fb_after_lock = send_fb_raw[send_fb_lock_open + len(send_fb_lock_raw):] if send_fb_lock_raw else ""
    send_fb_emit_raw = extract_function(send_fb_after_lock, "if (emitRxDiag)")
    send_fb_emit = compact(send_fb_emit_raw)
    cloud_run = compact(extract_function(cloud_src, "void Cloud::Run()"))
    cloud_signout = compact(extract_function(cloud_src, "void Cloud::SignOut()"))
    cloud_persist = compact(extract_function(cloud_src, "void Cloud::PersistCurrentState("))
    self_disc_pos = disconnect_fn.find("if(g_activeClientThread==this){m_running.store(false);m_state=State::Failed;return;}")
    life_lock_pos = disconnect_fn.find("std::lock_guardlifecycle(m_lifecycleMutex);")
    connect_self_pos = connect_fn.find("if(g_activeClientThread==this){")
    connect_life_pos = connect_fn.find("std::lock_guardlifecycle(m_lifecycleMutex);")
    return (
        "constexprintkMaxBurst=64;" in run_compact
        and "m_socket.RecvFrom(buf,sizeof(buf),from,burst==0?2:0)" in burst_loop
        and "c->HandleDatagram(buf,size_t(n),from);" in burst_loop
        and "m_peers" not in burst_loop
        and "if(ShouldPollReassemblyExpire(now,nextExpirePollNs)){PollReassemblyTimeouts(now);}" in run_compact
        and "if(r->HasPendingLoss()){m_feedbackNow.store(true,std::memory_order_relaxed);}" in on_packet
        and "StreamReassemblyExpireNs(id,m_remote,m_vpn)" in poll_timeouts
        and "m_pendingKeyframe[id]=true;" in poll_timeouts
        and "m_feedbackNow.store(true,std::memory_order_relaxed);" in poll_timeouts
        and "m_feedbackNow=true;" in reset_stream
        and "q.p99=samples[size_t((samples.size()-1)*99/100)];" in quantiles_ex
        and "m_decodeCount=0;" not in quantiles_ex
        and "AccumulateWeightedDiagSample(m_rxDiagQueueMs,m_rxDiagQueueSamples," in send_fb_locked
        # Each of the three averages is divided by its own weight: a window without a figure for
        # one of them (the PC sends none) must not pull that average down.
        and "AccumulateWeightedDiagSample(m_rxDiagDecodeMs,m_rxDiagDecodeSamples,fb.decodeMs,frameWeight);" in send_fb_locked
        and "AccumulateWeightedDiagSample(m_rxDiagNetworkMs,m_rxDiagNetworkSamples,fb.networkMs,frameWeight);" in send_fb_locked
        and "AccumulateWeightedDiagSample(m_rxDiagLatencyMs,m_rxDiagLatencySamples,fb.totalLatencyMs,frameWeight);" in send_fb_locked
        # Snapshot and zero m_rxDiag* under m_streamsMutex, then compute and log strictly from locals outside the lock.
        and "emitRxDiag=true;" in send_fb_locked
        and "rxDiagSecs=double(now-m_rxDiagStartNs)/1e9;" in send_fb_locked
        and "rxDiagBytes=m_rxDiagBytes;" in send_fb_locked
        and "rxDiagFragRecv=m_rxDiagFragRecv;" in send_fb_locked
        and "rxDiagFragRecovered=m_rxDiagFragRecovered;" in send_fb_locked
        and "rxDiagFragLost=m_rxDiagFragLost;" in send_fb_locked
        and "rxDiagFramesLost=m_rxDiagFramesLost;" in send_fb_locked
        and "rxDiagQueueSamples=m_rxDiagQueueSamples;" in send_fb_locked
        and "rxDiagDecodeSamples=m_rxDiagDecodeSamples;" in send_fb_locked
        and "rxDiagNetworkSamples=m_rxDiagNetworkSamples;" in send_fb_locked
        and "rxDiagLatencySamples=m_rxDiagLatencySamples;" in send_fb_locked
        and "rxDiagQueueMs=m_rxDiagQueueMs;" in send_fb_locked
        and "rxDiagDecodeMs=m_rxDiagDecodeMs;" in send_fb_locked
        and "rxDiagNetworkMs=m_rxDiagNetworkMs;" in send_fb_locked
        and "rxDiagLatencyMs=m_rxDiagLatencyMs;" in send_fb_locked
        and "rxDiagBaseMs=m_rxDiagBaseMs;" in send_fb_locked
        and "rxDiagBaseSeen=m_rxDiagBaseSeen;" in send_fb_locked
        and "m_rxDiagStartNs=now;" in send_fb_locked
        and "m_rxDiagBytes=m_rxDiagFragRecv=m_rxDiagFragRecovered=m_rxDiagFragLost=0;" in send_fb_locked
        and "m_rxDiagFramesLost=m_rxDiagSamples=m_rxDiagQueueSamples=0;" in send_fb_locked
        and "m_rxDiagDecodeSamples=m_rxDiagNetworkSamples=m_rxDiagLatencySamples=0;" in send_fb_locked
        and "m_rxDiagQueueMs=m_rxDiagDecodeMs=m_rxDiagNetworkMs=m_rxDiagLatencyMs=0;" in send_fb_locked
        and "m_rxDiagBaseMs=0;" in send_fb_locked
        and "m_rxDiagBaseSeen=false;" in send_fb_locked
        and "RC_LOGI(" not in send_fb_locked
        and "m_rxDiag" not in send_fb_emit
        and "constuint32_tfragTotal=rxDiagFragRecv+rxDiagFragRecovered+rxDiagFragLost;" in send_fb_emit
        and "constdoublelossPct=fragTotal?double(rxDiagFragLost)*100.0/fragTotal:0.0;" in send_fb_emit
        and "constuint32_tframesLostRate=rxDiagFramesLost?std::max<uint32_t>(1u,uint32_t(double(rxDiagFramesLost)/rxDiagSecs+0.5)):0u;" in send_fb_emit
        and "constdoublequeueAvgMs=rxDiagQueueSamples?(rxDiagQueueMs/rxDiagQueueSamples):0.0;" in send_fb_emit
        and "constdoubledecodeAvgMs=rxDiagDecodeSamples?(rxDiagDecodeMs/rxDiagDecodeSamples):0.0;" in send_fb_emit
        and "constdoublenetworkAvgMs=rxDiagNetworkSamples?(rxDiagNetworkMs/rxDiagNetworkSamples):0.0;" in send_fb_emit
        and "constdoublelatencyAvgMs=rxDiagLatencySamples?(rxDiagLatencyMs/rxDiagLatencySamples):0.0;" in send_fb_emit
        and '"rc vr rx 1s: %.1f Mbps in, loss %.1f%% (%u frags lost of %u, FEC recovered %u), "' in send_fb_emit_raw
        and '"%u frames lost/s, queue %.1f ms, decode %.1f ms, net spread %.1f ms, total latency %.1f ms, "' in send_fb_emit_raw
        and '"delayBase %s ms"' in send_fb_emit_raw
        and "double(rxDiagBytes)*8.0/rxDiagSecs/1e6,lossPct,rxDiagFragLost,fragTotal,rxDiagFragRecovered,"
            "framesLostRate,queueAvgMs,decodeAvgMs,networkAvgMs,latencyAvgMs,baseBuf" in send_fb_emit
        and "if(m_state==SignInState::SignedIn)m_pcs=std::move(pcs);" in cloud_run
        and "ActiveClientThreadGuardthreadGuard(this);" in run_compact
        and self_disc_pos >= 0
        and life_lock_pos > self_disc_pos
        # R33: Connect has the same self-thread hazard (it reassigns the joinable m_thread and takes
        # m_lifecycleMutex), and its guard must also precede the lifecycle lock. Pinned separately from
        # Disconnect so neither site can silently drop the check while the other one keeps it alive.
        and connect_self_pos >= 0
        and connect_life_pos > connect_self_pos
        and "if(n<0&&m_running)rc::SleepMs(50);" in disc_run
        and "message.dump(-1,'',false,json::error_handler_t::replace)" in send_ctrl
        and "hello.dump(-1,'',false,json::error_handler_t::replace)" in run_compact
        # R33 (v2.3.0-audit redesign): SignOut clears credentials under m_mutex and defers the disk
        # write to the request thread via PersistCurrentState(true) — no UI-thread disk I/O, no
        # try_to_lock best-effort gap. PersistCurrentState takes m_persistMutex first (never
        # m_refreshMutex, never across HTTP) and re-checks under m_mutex, so the last writer can
        # never resurrect stale credentials after a re-login. The guard spelling "!= SignedIn" plus
        # the m_refresh.empty() conjunct is load-bearing; a bare always-persist is the clobber this
        # pins.
        and "std::lock_guardlock(m_mutex);" in cloud_signout
        and "EnqueueRequest([this]{PersistCurrentState(true);});" in cloud_signout
        and "PersistCurrentState()" not in cloud_signout
        and "m_refreshMutex" not in cloud_persist
        and "std::lock_guardpersistLock(m_persistMutex);" in cloud_persist
        and "constboolsignedOut=m_refresh.empty()&&m_state!=SignInState::SignedIn;if(onlyIfSignedOut&&!signedOut){m_pendingSignOutPersist=false;return;}" in cloud_persist
    )


def check_vr_overlay_state_and_audio_controls(app_src: str, screens_src: str) -> bool:
    disconnect = compact(extract_function(app_src, "void App::DisconnectNow("))
    enter_mode = compact(extract_function(app_src, "void App::EnterMode("))
    home_idx = enter_mode.find("caseMode::Home:")
    conn_idx = enter_mode.find("caseMode::Connecting:")
    launch_idx = enter_mode.find("caseMode::LaunchingVr:")
    vr_idx = enter_mode.find("caseMode::Vr:")
    if min(home_idx, conn_idx, launch_idx, vr_idx) < 0:
        return False
    home_branch = enter_mode[home_idx:conn_idx]
    launch_branch = enter_mode[launch_idx:vr_idx]
    vr_branch = enter_mode[vr_idx:]

    vr_overlay = compact(extract_function(screens_src, "void BuildVrOverlay("))
    build_fn = compact(extract_function(screens_src, "void Build("))
    return (
        "m_vrOverlay=false;" in disconnect
        and "m_vrOverlay=false;" in home_branch
        and "m_vrOverlay=false;" in launch_branch
        and "m_vrOverlay=false;" in vr_branch
        and 'make("vr-overlay",1040,236,1.02f,false,BuildVrOverlay);' in build_fn
        and 'ui.Button("vr-mic",' in vr_overlay
        and "Platform::HasMicPermission()" in vr_overlay
        and 'ui.Bar("vr-vol",' in vr_overlay
        and "rc::bounds::kSpeakerVolumeMin,rc::bounds::kSpeakerVolumeMax" in vr_overlay
        and 'ui.Bar("vr-mic-vol",' in vr_overlay
        and "rc::bounds::kMicVolumeMin,rc::bounds::kMicVolumeMax" in vr_overlay
        and "app.ApplyAudioRuntimeFromSettings();" in vr_overlay
        and 'if(vrVolDirty&&!ui.IsHeld("vr-vol")){vrVolDirty=false;app.SaveSettings();}' in vr_overlay
        and 'if(vrMicVolDirty&&!ui.IsHeld("vr-mic-vol")){vrMicVolDirty=false;app.ApplyStreamSettings();}' in vr_overlay
    )


def check_ui_round8_fixes(screens_src: str, ui_src: str, window_src: str, ui_renderer_src: str,
                          text_wrap_src: str, window_hit_src: str, strings_src: str) -> bool:
    build_main = compact(extract_function(screens_src, "void BuildMain("))
    toggle_menu = compact(extract_function(screens_src, "void ToggleMenu("))
    vr_overlay = compact(extract_function(screens_src, "void BuildVrOverlay("))
    flush_fn = compact(extract_function(screens_src, "void FlushPendingSaves("))
    reset_armed = compact(extract_function(screens_src, "void ResetDisconnectArmed("))
    page_pcs = compact(extract_function(screens_src, "void PageComputers("))
    controllers = compact(extract_function(screens_src, "void PageControllers("))
    ui_check = compact(extract_function(ui_src, "bool Ui::Check("))
    ui_radio = compact(extract_function(ui_src, "bool Ui::Radio("))
    ui_row = compact(extract_function(ui_src, "bool Ui::Row("))
    wm_update = compact(extract_function(window_src, "void WindowManager::Update("))
    wrap_fn = compact(extract_function(ui_renderer_src, "float UiRenderer::WrapText("))
    wrap_logic = compact(text_wrap_src)
    hit_logic = compact(window_hit_src)
    trouble_pos = build_main.find("if(trouble&&!wasTrouble)")
    nav_pos = build_main.find("names[kPageCount]")
    return (
        # Held press stays with the capturing window and tracks the pane past its edge.
        "m_pressWindowId=hit.window->id;" in wm_update
        and "m_pressWindowId.clear();" in wm_update
        and "haveUv=ProjectContentUv(w,hands[h].origin,hands[h].dir,uv);" in wm_update
        and "bool ProjectContentUv(" in window_src
        and "requireBounds,float&tOut,float&uOut,float&vOut)" in hit_logic
        and hit_logic.count("if(requireBounds&&") >= 2
        and "if(z>R)continue;" in hit_logic
        and "if(m_pressHand>=0&&(hands[m_pressHand].triggerReleased||!hands[m_pressHand].valid)){m_pressHand=-1;m_pressWindowId.clear();}" in wm_update
        # Wrapping logic lives in a testable header; height limits truncate with an ellipsis.
        and '#include "text_wrap_logic.h"' in ui_renderer_src
        and "WrapTextLines(" in wrap_fn
        and "text,r.w,lineHeight,r.h," in wrap_fn
        and "maxLines=static_cast<int>(std::floor((maxHeight+0.5f)/lineHeight));" in wrap_logic
        and "IsCjkCodepoint(" in wrap_logic
        and "finishWithEllipsis(cur,wStart,sep);" in wrap_logic
        and "if(addSpace&&!all.empty())all.push_back('');" in wrap_logic
        and "while (bestCut > 0 && text[bestCut - 1] == ' ') --bestCut;" in ui_renderer_src
        # Per-surface two-press arm timers, reset when leaving computers or disconnecting.
        and "float g_disconnectArmedPage = -100.f;" in screens_src
        and "float g_disconnectArmedDock = -100.f;" in screens_src
        and "float g_disconnectArmedOverlay = -100.f;" in screens_src
        and re.search(r"\bg_disconnectArmed\b", compact(screens_src)) is None
        and "g_disconnectArmedPage=g_disconnectArmedDock=g_disconnectArmedOverlay=-100.f;" in reset_armed
        and "g_disconnectArmedPage<4.f" in page_pcs
        and "g_disconnectArmedOverlay<4.f" in vr_overlay
        and 'make("dock"' not in compact(screens_src)
        and 'action("menu-keyboard"' not in build_main
        and 'action("menu-recenter"' not in build_main
        and "app.ShowMonitors(!shown)" not in build_main
        and 'Tr("stat.latency")' in build_main
        and 'Tr("stat.fps")' in build_main
        and 'Tr("stat.bitrate")' in build_main
        and 'Tr("btn.chooseGame")' not in compact(screens_src)
        # Losing the connection switches to the computers page before anything is drawn that frame.
        and 0 <= trouble_pos < nav_pos
        and "if(!connected){ResetDisconnectArmed();g_stopSteamVrArmed=-100.f;}" in build_main
        and "if(g_page!=kVrGames)FlushVrQualitySettings(app);" in build_main
        # Deferred slider saves flush when the page/window goes away.
        and "FlushPendingSaves(app);" in toggle_menu
        and "FlushPendingSaves(app);" in vr_overlay
        and "FlushPendingSaves(app);" in build_main
        and "(!homeShown||g_page!=kControllers)" in flush_fn
        and 'if(!app.IsVisible("vr-overlay")){' in flush_fn
        and "bool&dragDeadzoneDirty=g_ctrlDeadzoneDirty;" in controllers
        and "bool&vrVolDirty=g_vrVolDirty;" in vr_overlay
        and "bool&vrMicVolDirty=g_vrMicVolDirty;" in vr_overlay
        and 'if(!app.IsVisible("home")&&g_page==kGames&&Connected(app))app.RequestGames();' in toggle_menu
        # Localized screen-reader text.
        and 'Tr("speech.selected")' in ui_radio
        and 'Tr("speech.selected")' in ui_row
        and 'Tr("speech.on")' in ui_check and 'Tr("speech.off")' in ui_check
        and '"speech.selected"' in strings_src
        and '"vr.decodeWallAction"' in strings_src
        and '"vr.foveatedExternalPc"' in strings_src
    )


def check_keyboard_super_and_shortcuts(keyboard_src: str, kb_layout_src: str) -> bool:
    press_fn = compact(extract_function(keyboard_src, "void Keyboard::Press("))
    bar_items = compact(extract_function(kb_layout_src, "Row Data::BarItems("))
    return (
        'elseif(a=="super"){m_st.meta=LockTap("super",m_st.meta,m_now);}' in press_fn
        and "ResolveMinimalFnKey((*digitKey)[0])" in press_fn
        and "ResolveShortcutCombo(a,combo)" in press_fn
        and 'if(a=="ctrl-alt-del")Flash("Ctrl+Alt+Del",1.2f);' in press_fn
        # The bar no longer exposes Win+V or Ctrl+Alt+Del: the drawer/legacy shortcuts were removed
        # to keep the keyboard strip compact (Press branches stay for older saved layouts).
        and '"win-v"' not in bar_items
        and '"ctrl-alt-del"' not in bar_items
    )


def check_keyboard_ime_badge(keyboard_src: str, kb_layout_src: str, logic_src: str, app_src: str,
                             charset: str) -> bool:
    # The PC's input method on the keyboard's bar: shown only once the PC has said what it is,
    # part of the bar's layout (so the bar is laid out again when it changes), tapped to switch
    # the input method over, forgotten when the PC goes, and drawn with glyphs the font has.
    press_fn = compact(extract_function(keyboard_src, "void Keyboard::Press("))
    size_fn = compact(extract_function(keyboard_src, "void Keyboard::Size("))
    sig = compact(extract_function(keyboard_src, "struct LayoutSig {"))
    set_fn = compact(extract_function(keyboard_src, "void Keyboard::SetPcImeState("))
    control_fn = compact(extract_function(app_src, "void App::HandleControl("))
    disconnect_fn = compact(extract_function(app_src, "void App::DisconnectNow("))
    bar_items = compact(extract_function(kb_layout_src, "Row Data::BarItems("))
    badge = compact(extract_function(logic_src, "inline std::string ImeBadge("))
    parse = compact(extract_function(logic_src, "inline ImeMode ParseImeMode("))
    return (
        'elseif(a=="ime"){RC_LOGI("Keyboard:askedthePCtoswitchitsinputmethod");if(m_out.imeToggle)m_out.imeToggle();}'
        in press_fn
        and 'k.act=="swipe"||k.act=="ime";' in press_fn
        and "conststd::stringime=ImeBadge(m_st.ime);" in size_fn
        # The badge's presence is layout geometry (the bar makes room for it, and the keys are
        # laid out again only for geometry); its glyph is style (a badge change does not drop
        # what is held or being typed).
        and "constLayoutSigcur{m_st.layout,m_st.page,m_st.lang,m_st.fmt,m_conf.bar,m_conf.bottom,m_st.lgroup,"
            "!ime.empty(),m_st.words,directVk," in size_fn
        and "constboolsameGeom=sameOwner&&g_kbCache.sig.sameGeometry(cur);" in size_fn
        and "constboolsameStyle=sameOwner&&g_kbCache.sig.sameStyle(cur);" in size_fn
        and "if(!sameGeom){for(intsl=0;sl<2;sl++)CancelSlot(sl);" in size_fn
        and "elseif(!sameStyle){Layout();g_kbCache.sig=cur;relaid=true;}" in size_fn
        and "returnhasImeBadge==o.hasImeBadge&&words==o.words&&" in sig
        and "bottom==o.bottom&&lgroup==o.lgroup;}" in sig
        and "returnswipe==o.swipe&&curved==o.curved&&panel==o.panel&&theme==o.theme&&ime==o.ime;" in sig
        and "if(now==m_st.ime)return;m_st.ime=std::move(now);" in set_fn
        # The PC's input method badge was removed from the keyboard bar (no icon, just repeated
        # its tooltip); the PC IME state still drives layout style/logging and the "ime" press
        # branch stays for compatibility, but BarItems must not inject a badge key again.
        and "ImeBadge(st.ime)" not in bar_items
        and 'Keybadge=t("ime","Inputmethod",false)' not in bar_items
        and 'if(mode=="native")returnImeMode::Native;' in parse
        and 'if(mode=="alphanumeric")returnImeMode::Alphanumeric;' in parse
        and 'caseImeMode::Unknown:return"";' in badge
        and 'caseImeMode::Alphanumeric:return"EN";' in badge
        and "中" in badge
        and "あ" in badge
        # The charset lists what is not ASCII: the two glyphs the badge borrows from it.
        and all(ch in charset for ch in "中あ")
        and 'kbOut.imeToggle=[this]{m_client.SendControl({{"type",rc::msg::kImeToggle}});};' in compact(app_src)
        and '}elseif(type==rc::msg::kImeState){'
        'm_keyboard.SetPcImeState(kb::ParseImeMode(JsonString(m,"mode")),JsonString(m,"lang"));}' in control_fn
        and 'm_keyboard.SetPcImeState(kb::ImeMode::Unknown,"");' in disconnect_fn
    )


def check_desktop_keyboard_mouse_capture(window_src: str, app_src: str, screens_src: str) -> bool:
    # A twoHands window (the keyboard) must own a trigger press only when that press STARTED
    # over its canvas; a visible keyboard hearing "trigger down" anywhere used to make
    # IsHandCapturedByUi() block the hand from desktop mouse routing, so clicking the streamed
    # desktop stopped working while the keyboard was open. The ownership survives the ray
    # sliding off the keyboard until release (hold-to-repeat / swipe typing).
    update_fn = compact(extract_function(window_src, "void WindowManager::Update("))
    capture_fn = compact(extract_function(window_src, "bool WindowManager::IsHandCapturedByUi("))
    desktop_fn = compact(extract_function(app_src, "void App::UpdateInput("))
    return (
        "constboolwasDown=p.down;" in update_fn
        and "p.pressed=over&&valid&&hands[h].triggerPressed;" in update_fn
        and "p.down=p.pressed||(wasDown&&valid&&hands[h].triggerDown);" in update_fn
        and "p.released=valid?((wasDown||p.pressed)&&hands[h].triggerReleased):wasDown;" in update_fn
        and "if(m_pressHand==h)returntrue;" in capture_fn
        # No `w->visible` guard: a keyboard close-bar press hides the keyboard while the trigger
        # is still down; its owned `down` must keep blocking desktop mouse until release.
        and "if(w&&!w->removed&&w->twoHands&&w->hands[h].down)returntrue;" in capture_fn
        # Same for a normal UI window that closes/hides mid-press: keep m_pressHand as a consumed
        # press, dropping only the window id, so it cannot fall through to a desktop click.
        and "if(!pressWin||pressWin->removed||pressWin->kind!=WindowKind::Ui||pressWin->twoHands||!pressWin->visible){m_pressWindowId.clear();pressWin=nullptr;}" in update_fn
        and "kb->twoHands=true;" in compact(screens_src)
        and "if(m_windows.IsHandCapturedByUi(h))returnfalse;" in desktop_fn
    )


def check_keyboard_round8_fixes(keyboard_src: str, kb_layout_src: str, logic_src: str, sound_src: str) -> bool:
    # Round 8 keyboard audit fixes (A -> fix -> B review): layout/style split, held-key and
    # typing correctness, ray hover, tooltip / flick-guide clamping, swipe warming off the
    # render thread, and the small input/visual polish. Each string pins one fixed spot.
    press_fn = compact(extract_function(keyboard_src, "void Keyboard::Press("))
    pressed_fn = compact(extract_function(keyboard_src, "void Keyboard::Pressed("))
    timers_fn = compact(extract_function(keyboard_src, "void Keyboard::Timers("))
    repeat_fn = compact(extract_function(keyboard_src, "std::string Keyboard::RepeatText("))
    type_char_fn = compact(extract_function(keyboard_src, "void Keyboard::TypeChar("))
    tap_char_fn = compact(extract_function(keyboard_src, "bool Keyboard::TapCharVk("))
    swipe_lang_fn = compact(extract_function(keyboard_src, "std::string Keyboard::SwipeLang("))
    real_swipe_fn = compact(extract_function(keyboard_src, "bool Keyboard::RealSwipe("))
    warm_swipe_fn = compact(extract_function(keyboard_src, "void Keyboard::WarmSwipe("))
    warm_loop_fn = compact(extract_function(keyboard_src, "void Keyboard::WarmLoop("))
    finish_fn = compact(extract_function(keyboard_src, "void Keyboard::FinishSwipe("))
    note_fn = compact(extract_function(keyboard_src, "void Keyboard::NoteWord("))
    replace_fn = compact(extract_function(keyboard_src, "void Keyboard::NoteWordReplaceLast("))
    size_fn = compact(extract_function(keyboard_src, "void Keyboard::Size("))
    update_words_fn = compact(extract_function(keyboard_src, "void Keyboard::UpdateWords("))
    layout_fn = compact(extract_function(keyboard_src, "void Keyboard::Layout("))
    draw_fn = compact(extract_function(keyboard_src, "void Keyboard::Draw("))
    drawkeys_fn = compact(extract_function(keyboard_src, "void Keyboard::DrawKeys("))
    overlays_fn = compact(extract_function(keyboard_src, "void Keyboard::DrawOverlays("))
    item_at_fn = compact(extract_function(keyboard_src, "int Keyboard::ItemAt("))
    input_fn = compact(extract_function(keyboard_src, "void Keyboard::Input("))
    conf_fn = compact(extract_function(keyboard_src, "void Keyboard::ConfChanged("))
    setvis_fn = compact(extract_function(keyboard_src, "void Keyboard::SetVisible("))
    cancel_fn = compact(extract_function(keyboard_src, "void Keyboard::CancelAllInput("))
    dtor = compact(extract_function(keyboard_src, "Keyboard::~Keyboard("))
    logic = compact(logic_src)
    sound = compact(sound_src)
    bar_items = compact(extract_function(kb_layout_src, "Row Data::BarItems("))
    return (
        # --- layout signature: geometry drops held keys, style does not
        "boolsameGeometry(constLayoutSig&o)const{returnhasImeBadge==o.hasImeBadge&&words==o.words&&" in compact(keyboard_src)
        and "elseif(!sameStyle){Layout();g_kbCache.sig=cur;relaid=true;}" in size_fn
        and "if(relaid&&m_st.swipe&&m_st.page==\"abc\")WarmSwipe();" in size_fn
        # --- layout rows: pages taller than the letter page make room; bar spacers scale by w
        and "constintlayoutRows=std::max(refRows,int(rows.size()));" in layout_fn
        and "need.push_back(k.spacer?barH*0.7f*k.w:barH*factor+m_gap);" in layout_fn
        and "constfloatby=below?top+layoutRows*m_uph+m_gap*0.6f:top;" in layout_fn
        and "?(layoutRows-int(rows.size()))/2.f:float(layoutRows-int(rows.size()));" in layout_fn
        and "constfloatgy=below&&!bar.empty()?by+barH+m_gap*2.0f:y0+layoutRows*m_uph+m_gap*0.6f;" in layout_fn
        # --- language picker text size cached until the layout changes
        and "m_panel={};}m_pickCapDirty=true;}" in layout_fn
        and "if(m_pickCapDirty){" in draw_fn
        # --- held keys: DirectVk hold-for-shift, hold-shift keeps the pre-press char, repeat reads after Press
        and "if(DirectVkActive()&&m_conf.hold!=\"shift\")return\"\";" in repeat_fn
        and "constboolmodsBefore=m_st.ctrl||m_st.altm||m_st.meta||m_st.fn;"
            "conststd::stringtypedBefore=m_conf.hold==\"shift\"?RepeatText(k):std::string();Press(k);"
            "conststd::stringtext=m_conf.hold==\"shift\"?typedBefore:(modsBefore?std::string():RepeatText(k));" in pressed_fn
        and "s.pressedUntil=now+0.11f;" in pressed_fn
        and "if(m_repeat&&m_repeat->slot!=sl){m_repeat.reset();}" in pressed_fn
        and "if(r->first){TypeChar(alt);NoteWord(k,alt);Sound(false);m_lastPress=now;}"
            "elseif(alt!=r->text){Tap(VK_BACK,false,false);TypeChar(alt);NoteWordReplaceLast(alt);Sound(false);}"
            "if(r->first||alt!=r->text)m_lastChar=Length(alt)==1?alt:\"\";"
            "if(m_st.shift){if(ShiftHeld())m_shiftTyped=true;elsem_st.shift=false;}m_repeat.reset();" in timers_fn
        and "TypeChar(r->text);NoteWord(k,r->text);m_lastChar=Length(r->text)==1?r->text:\"\";"
            "if(r->first){r->first=false;r->next=now+0.3f;m_lastPress=now;"
            "if(m_st.shift){if(ShiftHeld())m_shiftTyped=true;elsem_st.shift=false;}r->text=RepeatText(k);}}" in timers_fn
        and "if(m_repeat&&m_repeat->next<=now){if(m_repeat->since<0)m_repeat->since=now;"
            "constboolaccelerates=k.act==\"back\"||k.act==\"del\"||k.act==\"left\"||k.act==\"right\";"
            "m_repeat->next=now+kb::RepeatInterval(now-m_repeat->since,accelerates);}" in timers_fn
        and "!(g_kbCache.owner==this&&g_kbCache.hasCapsKey)){m_st.caps=true;" in timers_fn
        and "constboolpressShift=needShift||(mods&&m_st.shift);Tap(vk,true,false,pressShift);" in tap_char_fn
        and "voidKeyboard::TypeChar(conststd::string&c){if(DirectVkActive()&&c.size()==1&&TapCharVk(c,false))return;"
            "TypeText(c);}" in type_char_fn
        and "if(!TapCharVk(c,mods))TypeText(c);" in press_fn
        and "if((k.ch||k.sym||k.ins)&&m_st.shift){" in press_fn
        and "if(!m_st.swipe){m_swipeProbe=false;}"
            "elseif(lang.kana||lang.romaji||!lang.ime.empty()||lang.flick){Flash(\"Swipetypingisn'tavailablefor\"+lang.name+\"yet\");}"
            "elseif(DirectVkActive()){Flash(\"SwipetypingisoffwhiletypingtothePCdirectly\");}"
            "else{m_swipeProbe=true;WarmSwipe();}" in press_fn
        # --- word bar sees what was really typed
        and "conststd::stringc=k.ch?(typed.empty()?CharFor(k):typed):\"\";" in note_fn
        and "voidKeyboard::NoteWordReplaceLast(conststd::string&c){if(!m_st.words||DirectVkActive()||m_curWord.empty()||"
            "Length(c)!=1)return;" in replace_fn
        and "autocs=Chars(m_curWord);if(cs.empty())return;cs.back()=c;" in replace_fn
        # --- swipe warming on a worker thread; SwipeLang never waits for it and never parses
        and "m_warmStop=true;}m_warmCv.notify_one();if(m_warmThread.joinable())m_warmThread.join();" in dtor
        and "if(!m_decoder||!m_st.swipe)return;" in warm_swipe_fn
        and "if(lang.kana||lang.romaji||!lang.ime.empty()||lang.flick)return;" in warm_swipe_fn
        and "autokeys=m_st.page==\"abc\"?SwipeKeys(nullptr):std::map<std::string,Pt>{};"
            "if(keys.empty()&&!m_swipeProbe)return;" in warm_swipe_fn
        and "if(!m_warmThread.joinable())m_warmThread=std::thread([this]{WarmLoop();});" in warm_swipe_fn
        and "m_decoder->Warm(code,keys);boolok=false;{std::lock_guard<std::recursive_mutex>dl(m_decoder->Lock());"
            "ok=m_decoder->Available(code);}{std::lock_guard<std::mutex>l(m_warmLock);"
            "m_warmDoneCode=code;m_warmDoneOk=ok;}if(code!=\"en\"){boolmore=false;"
            "{std::lock_guard<std::mutex>l(m_warmLock);more=m_warmWanted||m_warmStop;}"
            "if(!more)m_decoder->Warm(\"en\",{});}" in warm_loop_fn
        and "if(lang.kana||lang.romaji||!lang.ime.empty()||lang.flick)return\"\";" in swipe_lang_fn
        and "std::lock_guard<std::mutex>wl(m_warmLock);if(m_warmDoneCode==code)returnm_warmDoneOk?code:\"\";"
            "if(m_warmActive==code||(m_warmWanted&&m_warmPendingCode==code))returncode;" in swipe_lang_fn
        and "std::unique_lock<std::recursive_mutex>l(m_decoder->Lock(),std::try_to_lock);if(!l.owns_lock()){"
            "if(m_swipeCodeOk&&m_swipeCode==code)returncode;return\"\";}" in swipe_lang_fn
        and "if(m_swipeProbe){constLang&lang=Data::Get().Language(m_st.lang);"
            "conststd::stringcode=lang.code.substr(0,lang.code.find('-'));booldone=false,ok=false;"
            "{std::lock_guard<std::mutex>l(m_warmLock);done=m_warmDoneCode==code;ok=m_warmDoneOk;}" in size_fn
        and "if(!m_st.swipe||DirectVkActive()||!m_decoder||lang.kana||lang.romaji||!lang.ime.empty()||lang.flick){m_swipeProbe=false;}"
            in size_fn
        and "}elseif(done){m_swipeProbe=false;if(!ok)Flash(\"Swipetypingisn'tavailablefor\"+lang.name+\"yet\");}}}" in size_fn
        and "if(!lang.kana&&!lang.romaji&&lang.ime.empty()&&!lang.flick){" in update_words_fn
        and "if(lang.kana||lang.romaji||!lang.ime.empty()||lang.flick){m_wordsDue=false;m_wordList={m_curWord};return;}"
            in update_words_fn
        and "if(kb::IsSwipeTrajectory(sw.keys.size(),length,KeyW()))sw.real=true;" in real_swipe_fn
        and "if(!kb::IsSwipeTrajectory(sw->keys.size(),length,kw)){" in finish_fn
        and "constboollangSupportsSwipe=!lang.kana&&!lang.romaji&&lang.ime.empty()&&!lang.flick;" in finish_fn
        and "Flash(\"Didn'tcatchthatword\");Sound(false);return;" in finish_fn
        # --- the small helpers live in the tested logic header
        and "inlineboolIsSwipeTrajectory(size_tkeyCount,floatlength,floatkeyWidth){returnkeyCount>=2&&"
            "length>=keyWidth*1.3f;}" in logic
        and "inlinefloatRepeatInterval(floatheldFor,boolaccelerates){if(!accelerates)return0.05f;"
            "returnheldFor<0.8f?0.07f:0.03f;}" in logic
        and "inlinefloatClampTooltipLeft(floatcenter,floatw,floatpanelWidth,floatmargin){constfloatwant=center-w/2;"
            "constfloatmaxLeft=panelWidth-w-margin;if(maxLeft<=margin)returnmargin;if(want<margin)returnmargin;"
            "if(want>maxLeft)returnmaxLeft;returnwant;}" in logic
        # --- ray input: hover clears off the panel (even with a bad position), gaps land on the nearest key, no ghost hover
        and "}elseif(!p.pressed){s.hover=-1;" in input_fn
        and "constfloattol=m_gap*0.55f;" in item_at_fn
        and "if(it.k.ghost)continue;" in item_at_fn
        and "if(it.k.ghost){intslot=-1;if(it.k.act.rfind(\"sugg:\",0)!=0||!ParseInt(it.k.act,5,slot))continue;"
            "if(swiping||slot<0||slot>=int(m_wordList.size()))continue;}" in overlays_fn
        # --- settings sync, tooltip / flick guide / toast fit inside the canvas
        and "constboollangChanged=m_st.lang!=m_conf.lang;" in conf_fn
        and "m_st.erecent=m_conf.recent;m_st.efav=m_conf.fav;" in conf_fn
        and "if(langChanged){m_st.alt=-1;m_swipeProbe=false;ClearComposition();}" in conf_fn
        and "if(!visible)CancelAllInput();}" in setvis_fn
        and "m_st.locks.clear();" in cancel_fn
        and "m_shiftLock.reset();m_st.alt=-1;ClearComposition();m_visualDirty=true;}" in cancel_fn
        and "constfloatbx=kb::ClampTooltipLeft((it.x0+it.x1)/2,w,m_W,6.f);" in overlays_fn
        and "gyc-=lift;" in overlays_fn
        and "if(gyc+1.45f*cell+4.f>m_H)cell=std::max(4.f,(m_H-gyc-4.f)/1.45f);" in overlays_fn
        and "DrawText(R,m_msg,cx-w/2+pad,cy,FitFont(R,m_msg,f,w-pad*2),Pal(\"text\"),true);" in overlays_fn
        and "constintsteps=std::clamp(int(segLen/9.f),1,64);" in overlays_fn
        # --- key visuals: Shift armed vs Caps locked, minimal Fn labels, mod/go label fit, press wash
        and "constboolshiftArmed=k.act==\"shift\"&&m_st.shift&&!capsOnShift;" in drawkeys_fn
        and "if(shiftArmed)R.RectBorder(box,Color{0,0,0,0},h*0.2f,colAccent,std::max(2.f,std::floor(h*0.07f)));"
            in drawkeys_fn
        and "conststd::stringname=fnKnown?d.FnName(k.act):\"F\"+std::to_string(minimalFnVk-kVkF1+1);"
            in drawkeys_fn
        and "constfloatpadL=h*0.24f,maxW=std::max(10.f,(x1-x0)-padL*1.6f);"
            "DrawText(R,label,x0+padL,cy,FitFont(R,label,h*0.26f,maxW),text,true);" in drawkeys_fn
        and "if(pressed)R.RectFill({it.x0+lw*2,it.y0+lw*2,it.W()-lw*4,kh-lw*4},Pal(\"accent\",0.35f),kh*0.16f);"
            in overlays_fn
        and "elseif(m_wordMode==\"type\"&&i>0)R.RectFill({x0+H*0.16f,m_stripY0+H*0.18f,x1-x0-H*0.32f,H*0.64f},"
            "Pal(\"mod\",0.55f),H*0.32f);" in overlays_fn
        # --- Flick's digits/symbols use Minimal's rows; the keyboard bar is one compact strip:
        # layouts, editing shortcuts, toggles and close together, without Ctrl+Alt+Del or the
        # "..." drawer (the drawer state and its keys were intentionally removed).
        and "if(lang.kana||lang.flick)layout=\"minimal\";" in compact(kb_layout_src)
        and 'Rowbar{minimal,full,advanced,Spacer(0.35f),b("undo","undo","Undo"),b("cut","cut","Cut"),' in bar_items
        and 'Spacer(0.35f),emoji,swipe,curve,panel,Spacer(0.35f),b("hide","close","Closekeyboard")};' in bar_items
        and '"ctrl-alt-del"' not in bar_items
        and "barMore.on=st.barMore;" not in bar_items
        and "bar.insert(bar.end(),drawer.begin(),drawer.end());" not in bar_items
        # --- click voices are capped so a burst of repeats is not a wall of noise
        and "m_voices.reserve(16);" in sound
        and "if(m_voices.size()<8)m_voices.push_back({&m_clicks[i],0});" in sound
    )


def check_background_sleep_disconnect(app_src: str, bgsleep_src: str) -> bool:
    # The 20 s background disconnect goes through the tested logic header, and a Failed session
    # (which Disconnect() keeps at Failed on purpose) stops re-arming it.
    fn = compact(extract_function(app_src, "void App::UpdateBackgroundSleep("))
    logic = compact(bgsleep_src)
    return (
        "if(ShouldRunBackgroundDisconnect(elapsedNs,kSleepDisconnectNs,m_disconnectRequested,m_client.GetState())){"
        in fn
        and "m_client.GetState()!=StreamClient::State::Idle" not in fn
        and "constboollive=state==StreamClient::State::Connecting||state==StreamClient::State::WaitingApproval||"
        "state==StreamClient::State::Connected;" in logic
        and "returnelapsedNs>=thresholdNs&&(live||!disconnectRequested);" in logic
    )


def check_launching_vr_frame_gate(app_src: str) -> bool:
    update_mode = compact(extract_function(app_src, "void App::UpdateMode("))
    enter_mode = compact(extract_function(app_src, "void App::EnterMode("))
    handle_ctrl = compact(extract_function(app_src, "void App::HandleControl("))
    latch_video = compact(extract_function(app_src, "void App::LatchVideo("))

    launch_pos = update_mode.find("if(m_mode==Mode::LaunchingVr){")
    vr_pos = update_mode.find("}elseif(m_mode==Mode::Vr){", launch_pos if launch_pos >= 0 else 0)
    launch_branch = update_mode[launch_pos:vr_pos] if launch_pos >= 0 and vr_pos > launch_pos else ""

    vr_state_pos = handle_ctrl.find("}elseif(type==rc::msg::kVrState){")
    games_pos = handle_ctrl.find("}elseif(type==rc::msg::kGames){", vr_state_pos if vr_state_pos >= 0 else 0)
    vr_state_branch = handle_ctrl[vr_state_pos:games_pos] if vr_state_pos >= 0 and games_pos > vr_state_pos else ""

    prev_pos = vr_state_branch.find("conststd::stringprevVrState=m_vrState;")
    assign_pos = vr_state_branch.find('m_vrState=JsonString(m,"state","idle");')
    return (
        'if(m_vrState=="running"&&m_vrHasFrame)EnterMode(Mode::Vr);' not in launch_branch
        and 'if(m_vrHasFrame&&m_vrState!="error"){' in launch_branch
        and 'if(m_vrState!="running"){' in launch_branch
        and 'm_vrState="running";' not in launch_branch
        and "EnterMode(Mode::Vr);" in launch_branch
        and "vrState=%s" in enter_mode
        and "hasFrame=%d" in enter_mode
        and "noPic=%.1fs" in enter_mode
        and 'if(m_vrState=="error")m_vrState="launching";' in enter_mode
        and prev_pos >= 0
        and assign_pos > prev_pos
        and "if(m_vrState!=prevVrState){" in vr_state_branch
        and 'RC_LOGI("VRstatesync:%s->%s(' in vr_state_branch
        and "m_vrHasFrame=true;" in latch_video
    )


def check_reconnect_recovery_policy(app_src: str, app_h_src: str, policy_src: str) -> bool:
    pol = compact(policy_src)
    tick = compact(extract_function(app_src, "void App::ReconnectTick("))
    update = compact(extract_function(app_src, "void App::UpdateMode("))
    lan = compact(extract_function(app_src, "void App::ConnectLan("))
    cloud = compact(extract_function(app_src, "void App::ConnectCloud("))
    disc = compact(extract_function(app_src, "void App::DisconnectNow("))
    conn_reconnecting = compact(extract_function(app_h_src, "bool Reconnecting() const"))
    dismiss = compact(extract_function(app_h_src, "void DismissProblem()"))
    return (
        "kReconnectWindowSec=60.f" in pol
        and "kReconnectRetryIntervalSec=4.f" in pol
        and "retryUntil=nowSec+kReconnectWindowSec;" in pol
        and "lastRetry=nowSec-kReconnectRetryIntervalSec;" in pol
        and "returnReconnectWindowOpen(retryUntil,nowSec)||autoConnecting;" in pol
        and "returnnowSec<lastRetry||nowSec-lastRetry>=kReconnectRetryIntervalSec;" in pol
        and "retryUntil=0.f;autoConnecting=false;" in pol
        and "rc::ReconnectActive(m_retryUntil,m_time,m_reconnectAutoConnecting&&m_mode==Mode::Connecting)" in conn_reconnecting
        and "rc::ReconnectCancel(m_retryUntil,m_reconnectAutoConnecting);" in dismiss
        and "if(!rc::ReconnectShouldAttempt(m_retryUntil,m_lastRetry,m_time))return;" in tick
        and "m_retryAttempt++;RetryConnection();" in tick
        and "m_reconnectAutoConnecting=(m_mode==Mode::Connecting);" in tick
        and "rc::ReconnectStartWindow(m_time,m_retryUntil,m_lastRetry,m_retryAttempt);" in update
        and "constboolreconnecting=Reconnecting();" in update
        and "constboollaunchSteamVr=m_settings.autoLaunchSteamVr&&!reconnecting;" in update
        and "if(m_settings.uiSounds&&!rc::ReconnectWindowOpen(m_retryUntil,m_time))" in update
        and "m_retryUntil=m_time+20.f;" not in update
        and "m_reconnectAutoConnecting=false;" in lan
        and "m_reconnectAutoConnecting=false;" in cloud
        and "m_retryUntil=0;" in disc
        and "m_reconnectAutoConnecting=false;" in disc
    )

def main() -> int:
    app_src = APP.read_text(encoding="utf-8")
    app_h_src = APP_H.read_text(encoding="utf-8")
    reconnect_policy_src = RECONNECT_POLICY.read_text(encoding="utf-8")
    bgsleep_src = BG_SLEEP.read_text(encoding="utf-8")
    screens_src = SCREENS.read_text(encoding="utf-8")
    ui_src = UI.read_text(encoding="utf-8")
    window_src = WINDOW.read_text(encoding="utf-8")
    scene_src = SCENE.read_text(encoding="utf-8")
    sky_src = SKY.read_text(encoding="utf-8")
    xr_src = XR.read_text(encoding="utf-8")
    xr_input_src = XR_INPUT.read_text(encoding="utf-8")
    hand_switch_src = HAND_SWITCH_POLICY.read_text(encoding="utf-8")
    xr_loader_src = XR_LOADER.read_text(encoding="utf-8")
    pico_headset_src = PICO_HEADSET.read_text(encoding="utf-8")
    stream_client_src = STREAM_CLIENT.read_text(encoding="utf-8")
    cloud_src = CLOUD.read_text(encoding="utf-8")
    keyboard_src = KEYBOARD.read_text(encoding="utf-8")
    kb_layout_src = KB_LAYOUT.read_text(encoding="utf-8")
    keyboard_logic_src = KEYBOARD_LOGIC.read_text(encoding="utf-8")
    kb_sound_src = KB_SOUND.read_text(encoding="utf-8")
    charset = CHARSET.read_text(encoding="utf-8")
    ui_renderer_src = UI_RENDERER.read_text(encoding="utf-8")
    text_wrap_src = TEXT_WRAP.read_text(encoding="utf-8")
    window_hit_src = WINDOW_HIT.read_text(encoding="utf-8")
    strings_src = STRINGS.read_text(encoding="utf-8")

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
        ("desktop_mixed_layout_overlap_guard", check_desktop_mixed_layout_overlap_guard(app_src)),
        ("removed_desktop_stream_drops_state",
         check_removed_desktop_stream_drops_state(app_src, stream_client_src, window_src, ui_src)),
        ("desktop_menu_stack_and_layout_persist", check_desktop_menu_stack_and_layout_persist(app_src)),
        ("desktop_controls_hide_until_pointed", check_desktop_controls_hide_until_pointed(app_src)),
        ("desktop_recenter_keeps_arrangement", check_desktop_recenter_keeps_arrangement(app_src)),
        ("keyboard_remembers_pose", check_keyboard_remembers_pose(app_src)),
        ("ui_overlap_guards", check_ui_overlap_guards(screens_src, ui_src)),
        ("ui_scroll_thumb_clamp", check_ui_scroll_thumb_clamp(ui_src)),
        ("desktop_mouse_and_secondary_aim", check_desktop_mouse_and_secondary_aim(app_src)),
        ("ray_emphasis_and_instant_menu_visibility",
         check_ray_emphasis_and_instant_menu_visibility(app_src, window_src)),
        ("keyboard_advanced_side_alignment", check_keyboard_advanced_side_alignment(kb_layout_src)),
        ("lifecycle_and_safety_guards", check_lifecycle_and_safety_guards(app_src, ui_src, window_src, scene_src, xr_src)),
        ("cross_device_xr_compat", check_cross_device_xr_compat(app_src, xr_src)),
        ("xr_input_hand_vs_controller_and_aim_fallback", check_xr_input_hand_vs_controller_and_aim_fallback(xr_input_src, hand_switch_src)),
        ("codec_fallback_preserved_on_non_codec_settings", check_codec_fallback_preserved_on_non_codec_settings(app_src)),
        ("pico_desktop_input_and_ray_hardening", check_pico_desktop_input_and_ray_hardening(app_src, xr_src, xr_input_src, hand_switch_src, scene_src, pico_headset_src)),
        ("pico_ultra_loader_exclusion", check_pico_ultra_loader_exclusion(xr_loader_src)),
        ("stream_client_and_cloud_guards", check_stream_client_and_cloud_guards(stream_client_src, cloud_src)),
        ("vr_overlay_state_and_audio_controls", check_vr_overlay_state_and_audio_controls(app_src, screens_src)),
        ("ui_round8_fixes", check_ui_round8_fixes(screens_src, ui_src, window_src, ui_renderer_src, text_wrap_src,
                                                  window_hit_src, strings_src)),
        ("keyboard_super_and_shortcuts", check_keyboard_super_and_shortcuts(keyboard_src, kb_layout_src)),
        ("keyboard_ime_badge", check_keyboard_ime_badge(keyboard_src, kb_layout_src, keyboard_logic_src, app_src, charset)),
        ("desktop_keyboard_mouse_capture", check_desktop_keyboard_mouse_capture(window_src, app_src, screens_src)),
        ("keyboard_round8_fixes", check_keyboard_round8_fixes(keyboard_src, kb_layout_src, keyboard_logic_src, kb_sound_src)),
        ("background_sleep_disconnect", check_background_sleep_disconnect(app_src, bgsleep_src)),
        ("launching_vr_frame_gate", check_launching_vr_frame_gate(app_src)),
        ("reconnect_recovery_policy", check_reconnect_recovery_policy(app_src, app_h_src, reconnect_policy_src)),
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
        ("desktop_mixed_layout_overlap_guard:block_removed", check_desktop_mixed_layout_overlap_guard(
            app_src.replace("if (remembered > 0 && remembered < order.size()) {", "if (false) {", 1)
        )),
        ("desktop_mixed_layout_overlap_guard:locked_mask_dropped", check_desktop_mixed_layout_overlap_guard(
            app_src.replace("layLocked.push_back(e.fromMemory);", "layLocked.push_back(false);", 1)
        )),
        ("desktop_mixed_layout_overlap_guard:locked_call_reverted", check_desktop_mixed_layout_overlap_guard(
            app_src.replace(
                "ResolveMonitorArcOverlap(layYaws, layWidths, layDists, 0.10f, anchorIdx, layHeights,\n"
                "                                         layYCenters, true, layLocked)",
                "ResolveMonitorArcOverlap(layYaws, layWidths, layDists, 0.10f, anchorIdx, layHeights,\n"
                "                                         layYCenters)", 1)
        )),
        ("desktop_mixed_layout_overlap_guard:writeback_guard_dropped", check_desktop_mixed_layout_overlap_guard(
            app_src.replace("if (mons[i].fromMemory) continue;", "/* dropped */", 1)
        )),
        ("desktop_mixed_layout_overlap_guard:capture_dropped", check_desktop_mixed_layout_overlap_guard(
            app_src.replace(
                "            if (!m_desktopStreams.empty())\n"
                "                m_settings.desktopLayouts =\n"
                "                    CaptureDesktopWindowLayouts(m_windows, m_desktopStreams, m_head);\n",
                "", 1)
        )),
        ("desktop_controls_hide_until_pointed:chrome", check_desktop_controls_hide_until_pointed(
            app_src.replace("w->showChrome = false;", "w->showChrome = true;", 1)
        )),
        ("desktop_controls_hide_until_pointed:menu", check_desktop_controls_hide_until_pointed(
            app_src.replace("if (m_handState[h].menu) screens::ToggleMenu(*this);", "", 1)
        )),
        ("desktop_menu_stack_and_layout_persist:floor", check_desktop_menu_stack_and_layout_persist(
            app_src.replace("menuDist = PanelDistanceInFrontOfMonitor(menuDist, nearestMonitorFront, 0.25f);",
                            "menuDist = std::min(menuDist, std::max(0.85f, nearestMonitorFront - 0.25f));", 1)
        )),
        ("desktop_recenter_keeps_arrangement:relayout", check_desktop_recenter_keeps_arrangement(
            app_src.replace("Desktop recenter: kept arrangement", "Desktop recenter: reset arrangement", 1)
        )),
        ("desktop_recenter_keeps_arrangement:unlink", check_desktop_recenter_keeps_arrangement(
            app_src.replace("    (void)anchor;\n    m_dockDragLink.active = false;", "    m_dockDragLink.active = false;", 1)
        )),
        ("keyboard_remembers_pose:replace", check_keyboard_remembers_pose(
            app_src.replace("PlaceOrRestoreKeyboard(w);", "w->pose = PlaceKeyboard();", 1)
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
        ("ray_emphasis_and_instant_menu_visibility:activeDot", check_ray_emphasis_and_instant_menu_visibility(
            app_src.replace("0.0135f * aimScale, Color(0.20f, 0.80f, 1.0f, 0.92f)",
                            "0.0045f, Color(1.0f, 1.0f, 1.0f, 0.45f)", 1), window_src
        )),
        ("ray_emphasis_and_instant_menu_visibility:hideFade", check_ray_emphasis_and_instant_menu_visibility(
            app_src, window_src.replace("w->appear = w->visible ? 1.f : 0.f;",
                                        "w->appear = Damp(w->appear, w->visible ? 1.f : 0.f, 14.f, dt);", 1)
        )),
        ("ray_emphasis_and_instant_menu_visibility:hiddenDrawn", check_ray_emphasis_and_instant_menu_visibility(
            app_src, window_src.replace("return !w || w->removed || !w->visible ||", "return !w || w->removed ||", 1)
        )),
        ("keyboard_advanced_side_alignment:topSpacer", check_keyboard_advanced_side_alignment(
            kb_layout_src.replace("Spacer(4.0f)", "Spacer(4.5f)", 1)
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
                                 "const bool isControllerProfile =", 1),
            hand_switch_src
        )),
        ("xr_input:controllerBusyGate", check_xr_input_hand_vs_controller_and_aim_fallback(
            xr_input_src,
            hand_switch_src.replace("const bool activeControllerPose = s.isControllerProfile && s.poseActiveOrValid;",
                                    "const bool activeControllerPose = s.poseActiveOrValid;", 1)
        )),
        ("xr_input:aimFallback", check_xr_input_hand_vs_controller_and_aim_fallback(
            xr_input_src.replace("h.aim = aimPose;\n                    h.aimValid = true;", "", 1),
            hand_switch_src
        )),
        ("xr_input:handAimPoseOverwritten", check_xr_input_hand_vs_controller_and_aim_fallback(
            xr_input_src.replace(
                "if (isHandProfile && (m_legacyPicoSkippedExtHand || !m_aimPoseActive[i])) h.aimValid = false;",
                "if (isHandProfile) h.aimValid = false;",
                1,
            ),
            hand_switch_src
        )),
        ("codec_fallback_preserved:unconditionalClear", check_codec_fallback_preserved_on_non_codec_settings(
            app_src.replace(
                'if (previousSnapshot.value("codec", std::string()) != m_settings.codec ||\n'
                '            previousSnapshot.value("tenBit", false) != m_settings.tenBit) {\n'
                '            m_runtimeCodecFallback.clear();\n'
                '            m_decoderFailStreak.clear();\n'
                '        }',
                "m_runtimeCodecFallback.clear();\n        m_decoderFailStreak.clear();",
                1,
            )
        )),
        ("codec_fallback_preserved:sendHeldUnderDecoderLock",
         check_codec_fallback_preserved_on_non_codec_settings(
             app_src.replace(
                 "            m_decoderFailStreak.clear();\n        }\n    }\n"
                 "    m_displayHzForPc = 0;\n    m_displayOffSince = -1;\n"
                 "    // Send the settings update outside m_decoderMutex: a blocked control socket must not\n"
                 "    // stall the decoder thread waiting on the same lock.\n"
                 "    if (m_client.GetState() == StreamClient::State::Connected)\n"
                 "        m_client.SendControl(SettingsUpdateForPc());",
                 "            m_decoderFailStreak.clear();\n        }\n"
                 "    m_displayHzForPc = 0;\n    m_displayOffSince = -1;\n"
                 "    if (m_client.GetState() == StreamClient::State::Connected)\n"
                 "        m_client.SendControl(SettingsUpdateForPc());\n    }",
                 1,
             )
         )),
        ("pico_desktop_input:simpleControllerProfile", check_pico_desktop_input_and_ray_hardening(
            app_src, xr_src,
            xr_input_src.replace("if (XR_SUCCEEDED(simpleRes)) {\n        m_controllerProfiles.push_back(simplePath);\n    }", "", 1),
            hand_switch_src,
            scene_src, pico_headset_src
        )),
        ("pico_desktop_input:explicitCtrlNoHijack", check_pico_desktop_input_and_ray_hardening(
            app_src, xr_src, xr_input_src,
            hand_switch_src.replace("(s.explicitControllerProfile && !s.simultaneous &&", "(false && !s.simultaneous &&", 1),
            scene_src, pico_headset_src
        )),
        ("pico_desktop_input:gripToAimFallback", check_pico_desktop_input_and_ray_hardening(
            app_src, xr_src,
            xr_input_src.replace("if (!h.aimValid && h.gripValid) {\n            h.aim = h.grip;\n            h.aimValid = true;\n        }", "", 1),
            hand_switch_src,
            scene_src, pico_headset_src
        )),
        ("pico_desktop_input:gripPoseActive", check_pico_desktop_input_and_ray_hardening(
            app_src, xr_src,
            xr_input_src.replace("h.active = aimPoseActive || gripPoseActive;", "h.active = aimPoseActive;", 1),
            hand_switch_src,
            scene_src, pico_headset_src
        )),
        ("pico_desktop_input:profileChangedEvent", check_pico_desktop_input_and_ray_hardening(
            app_src,
            xr_src.replace("case XR_TYPE_EVENT_DATA_INTERACTION_PROFILE_CHANGED:", "case XR_TYPE_UNKNOWN:", 1),
            xr_input_src, hand_switch_src, scene_src, pico_headset_src
        )),
        ("pico_desktop_input:smoothDirFiniteGuard", check_pico_desktop_input_and_ray_hardening(
            app_src.replace("if (!std::isfinite(smooth.x) || !std::isfinite(smooth.y) || !std::isfinite(smooth.z)) smooth = target;", "", 1),
            xr_src, xr_input_src, hand_switch_src, scene_src, pico_headset_src
        )),
        ("pico_desktop_input:beamCullDepthGuard", check_pico_desktop_input_and_ray_hardening(
            app_src, xr_src, xr_input_src, hand_switch_src,
            scene_src.replace("glDisable(GL_CULL_FACE);\n    glEnable(GL_DEPTH_TEST);\n    glDepthFunc(GL_LEQUAL);", "", 1),
            pico_headset_src
        )),
        ("pico_desktop_input:touchThumbrestFalse", check_pico_desktop_input_and_ray_hardening(
            app_src, xr_src, xr_input_src, hand_switch_src, scene_src,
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
        ("stream_client:quantilesExResetRing", check_stream_client_and_cloud_guards(
            stream_client_src.replace(
                "q.p99 = samples[size_t((samples.size() - 1) * 99 / 100)];",
                "m_decodeCount = 0; q.p99 = samples[size_t((samples.size() - 1) * 99 / 100)];",
                1,
            ),
            cloud_src,
        )),
        ("stream_client:unweightedRxDiagQueue", check_stream_client_and_cloud_guards(
            stream_client_src.replace(
                "AccumulateWeightedDiagSample(m_rxDiagQueueMs, m_rxDiagQueueSamples,",
                "m_rxDiagQueueMs += fb.queueDelayMs; ++m_rxDiagQueueSamples; //",
                1,
            ),
            cloud_src,
        )),
        ("stream_client:rxDiagSharedDenominator", check_stream_client_and_cloud_guards(
            stream_client_src.replace(
                "AccumulateWeightedDiagSample(m_rxDiagDecodeMs, m_rxDiagDecodeSamples, fb.decodeMs, frameWeight);",
                "if (std::isfinite(fb.decodeMs)) m_rxDiagDecodeMs += double(fb.decodeMs) * double(frameWeight); "
                "m_rxDiagDecodeSamples += frameWeight; //",
                1,
            ),
            cloud_src,
        )),
        ("stream_client:rxDiagDecodeDividesByAllFrames", check_stream_client_and_cloud_guards(
            stream_client_src.replace(
                "const double decodeAvgMs = rxDiagDecodeSamples ? (rxDiagDecodeMs / rxDiagDecodeSamples) : 0.0;",
                "const double decodeAvgMs = m_rxDiagSamples ? (rxDiagDecodeMs / m_rxDiagSamples) : 0.0;",
                1,
            ),
            cloud_src,
        )),
        ("stream_client:rxDiagDropLockedReset", check_stream_client_and_cloud_guards(
            stream_client_src.replace(
                "m_rxDiagDecodeSamples = m_rxDiagNetworkSamples = m_rxDiagLatencySamples = 0;",
                "",
                1,
            ),
            cloud_src,
        )),
        ("stream_client:rxDiagLogReadsMember", check_stream_client_and_cloud_guards(
            stream_client_src.replace(
                "double(rxDiagBytes) * 8.0 / rxDiagSecs / 1e6",
                "double(m_rxDiagBytes) * 8.0 / rxDiagSecs / 1e6",
                1,
            ),
            cloud_src,
        )),
        ("stream_client:rxDiagSnapshotMissing", check_stream_client_and_cloud_guards(
            stream_client_src.replace(
                "rxDiagDecodeSamples = m_rxDiagDecodeSamples;",
                "",
                1,
            ),
            cloud_src,
        )),
        ("stream_client:dropOnPacketPendingLossTrigger", check_stream_client_and_cloud_guards(
            stream_client_src.replace(
                "if (r->HasPendingLoss()) {\n                m_feedbackNow.store(true, std::memory_order_relaxed);\n            }",
                "",
                1,
            ),
            cloud_src,
        )),
        ("stream_client:dropRunReassemblyExpirePoll", check_stream_client_and_cloud_guards(
            stream_client_src.replace(
                "if (ShouldPollReassemblyExpire(now, nextExpirePollNs)) {\n            PollReassemblyTimeouts(now);\n        }",
                "",
                1,
            ),
            cloud_src,
        )),
        ("stream_client:dropPollPendingKeyframeLatch", check_stream_client_and_cloud_guards(
            stream_client_src.replace(
                "m_pendingKeyframe[id] = true;\n                anyLost = true;",
                "anyLost = true;",
                1,
            ),
            cloud_src,
        )),
        ("cloud:signedInGuard", check_stream_client_and_cloud_guards(
            stream_client_src,
            cloud_src.replace("if (m_state == SignInState::SignedIn) m_pcs = std::move(pcs);",
                              "m_pcs = std::move(pcs);", 1)
        )),
        ("stream_client:disconnectSelfThreadDeadlock", check_stream_client_and_cloud_guards(
            # R33: site-anchored. Connect now has the identical guard line, so a bare first-occurrence
            # replace mutated Connect and left Disconnect intact - the check passed and this entry
            # became a silent no-op.
            stream_client_src.replace(
                "    if (g_activeClientThread == this) {\n"
                "        // Called from a callback on m_thread while another thread may already hold",
                "    if (false) {\n"
                "        // Called from a callback on m_thread while another thread may already hold", 1),
            cloud_src,
        )),
        ("stream_client:connectSelfThreadDeadlock", check_stream_client_and_cloud_guards(
            stream_client_src.replace(
                "    if (g_activeClientThread == this) {\n"
                "        // Joining or overwriting m_thread from inside its own callback",
                "    if (false) {\n"
                "        // Joining or overwriting m_thread from inside its own callback", 1),
            cloud_src,
        )),
        ("stream_client:discoverySocketErrorSpin", check_stream_client_and_cloud_guards(
            stream_client_src.replace("if (n < 0 && m_running) rc::SleepMs(50);", "", 1),
            cloud_src,
        )),
        ("stream_client:sendControlStrictDump", check_stream_client_and_cloud_guards(
            stream_client_src.replace("message.dump(-1, ' ', false, json::error_handler_t::replace)",
                                      "message.dump()", 1),
            cloud_src,
        )),
        ("stream_client:helloStrictDump", check_stream_client_and_cloud_guards(
            stream_client_src.replace("hello.dump(-1, ' ', false, json::error_handler_t::replace)",
                                      "hello.dump()", 1),
            cloud_src,
        )),
        ("cloud:signOutBlocksOnRefreshMutex", check_stream_client_and_cloud_guards(
            stream_client_src,
            # v2.3.0-audit redesign: SignOut must not touch disk on the caller thread at all —
            # mutating the deferred EnqueueRequest into a synchronous persist trips the needle.
            cloud_src.replace("EnqueueRequest([this] { PersistCurrentState(/*onlyIfSignedOut=*/true); });",
                              "PersistCurrentState(/*onlyIfSignedOut=*/true);", 1),
        )),
        ("cloud:signOutDeferredPersistClobbersReSignIn", check_stream_client_and_cloud_guards(
            stream_client_src,
            # R33: drops the re-check entirely (unconditional deferred wipe), which is the
            # regression this pins; if the pattern ever stops matching, cloud_src stays unmodified and
            # the unmodified source passes, so this fails loudly instead of degrading into a no-op.
            cloud_src.replace("if (onlyIfSignedOut && !signedOut) {", "if (false) {", 1),
        )),
        ("vr_overlay:disconnectReset", check_vr_overlay_state_and_audio_controls(
            app_src.replace("m_vrLeftByUser = false;\n    m_vrOverlay = false;",
                            "m_vrLeftByUser = false;", 1),
            screens_src,
        )),
        ("vr_overlay:enterModeVrReset", check_vr_overlay_state_and_audio_controls(
            app_src.replace("case Mode::Vr:\n            SetDecoderWatchdogSuspended(false);\n            m_vrOverlay = false;",
                            "case Mode::Vr:\n            SetDecoderWatchdogSuspended(false);", 1),
            screens_src,
        )),
        ("vr_overlay:windowHeight", check_vr_overlay_state_and_audio_controls(
            app_src,
            screens_src.replace('make("vr-overlay", 1040, 236, 1.02f, false, BuildVrOverlay);',
                                'make("vr-overlay", 1040, 166, 1.02f, false, BuildVrOverlay);', 1),
        )),
        ("vr_overlay:volReleaseSaveGuard", check_vr_overlay_state_and_audio_controls(
            app_src,
            screens_src.replace('if (vrVolDirty && !ui.IsHeld("vr-vol")) {', 'if (false) {', 1),
        )),
        ("keyboard:superBranch", check_keyboard_super_and_shortcuts(
            keyboard_src.replace('} else if (a == "super") {\n            m_st.meta = LockTap("super", m_st.meta, m_now);', "", 1),
            kb_layout_src,
        )),
        ("keyboard:minimalFnHelper", check_keyboard_super_and_shortcuts(
            keyboard_src.replace("ResolveMinimalFnKey((*digitKey)[0])", "0", 1),
            kb_layout_src,
        )),
        ("keyboard:shortcutCombo", check_keyboard_super_and_shortcuts(
            keyboard_src.replace("ResolveShortcutCombo(a, combo)", "0", 1),
            kb_layout_src,
        )),
        ("keyboard:barCtrlAltDelBack", check_keyboard_super_and_shortcuts(
            keyboard_src,
            kb_layout_src.replace('b("hide", "close", "Close keyboard")',
                                  'b("ctrl-alt-del", "ctrl-alt-del", "Ctrl+Alt+Del"), b("hide", "close", "Close keyboard")', 1),
        )),
        ("keyboard:imeBadgeDoesNotSwitch", check_keyboard_ime_badge(
            keyboard_src.replace("if (m_out.imeToggle) m_out.imeToggle();", "if (false) m_out.imeToggle();", 1),
            kb_layout_src, keyboard_logic_src, app_src, charset,
        )),
        ("desktop_keyboard_mouse_capture:anyTrigger", check_desktop_keyboard_mouse_capture(
            window_src.replace("p.down = p.pressed || (wasDown && valid && hands[h].triggerDown);",
                               "p.down = valid && hands[h].triggerDown;", 1),
            app_src, screens_src,
        )),
        ("desktop_keyboard_mouse_capture:pressOffKeyboard", check_desktop_keyboard_mouse_capture(
            window_src.replace("p.pressed = over && valid && hands[h].triggerPressed;",
                               "p.pressed = valid && hands[h].triggerPressed;", 1),
            app_src, screens_src,
        )),
        ("desktop_keyboard_mouse_capture:hiddenKeyboardLeak", check_desktop_keyboard_mouse_capture(
            window_src.replace("if (w && !w->removed && w->twoHands && w->hands[h].down) return true;",
                               "if (w && !w->removed && w->visible && w->twoHands && w->hands[h].down) return true;", 1),
            app_src, screens_src,
        )),
        ("desktop_keyboard_mouse_capture:closedUiPressFallsThrough", check_desktop_keyboard_mouse_capture(
            window_src.replace("            m_pressWindowId.clear();\n            pressWin = nullptr;",
                               "            m_pressHand = -1;\n            m_pressWindowId.clear();\n            pressWin = nullptr;", 1),
            app_src, screens_src,
        )),
        ("keyboard:imeBadgeNotLaidOutAgain", check_keyboard_ime_badge(
            keyboard_src.replace("!ime.empty(), m_st.words, directVk,", "false, m_st.words, directVk,", 1),
            kb_layout_src, keyboard_logic_src, app_src, charset,
        )),
        ("keyboard:imeBadgeLabelNotRefreshed", check_keyboard_ime_badge(
            keyboard_src.replace(" && theme == o.theme && ime == o.ime;", " && theme == o.theme;", 1),
            kb_layout_src, keyboard_logic_src, app_src, charset,
        )),
        ("keyboard:styleChangeDropsHeldKeys", check_keyboard_ime_badge(
            keyboard_src.replace("        // being typed or held carries on\n        Layout();",
                                 "        // being typed or held carries on\n        CancelSlot(0);\n        Layout();", 1),
            kb_layout_src, keyboard_logic_src, app_src, charset,
        )),
        ("kb_layout:imeBadgeBack", check_keyboard_ime_badge(
            keyboard_src,
            kb_layout_src.replace("Key minimal = b(",
                                  'Key badge = b("ime", ImeBadge(st.ime), "Input method");\n    Key minimal = b(', 1),
            keyboard_logic_src, app_src, charset,
        )),
        ("keyboard_logic:imeBadgeGlyphNotInFont", check_keyboard_ime_badge(
            keyboard_src, kb_layout_src,
            keyboard_logic_src.replace('if (ime.lang == "zh") return "中";', 'if (ime.lang == "zh") return "英";', 1),
            app_src, charset,
        )),
        ("keyboard_logic:imeModeTakenLoosely", check_keyboard_ime_badge(
            keyboard_src, kb_layout_src,
            keyboard_logic_src.replace('if (mode == "native") return ImeMode::Native;',
                                       'if (mode != "") return ImeMode::Native;', 1),
            app_src, charset,
        )),
        ("app:imeStateFromPcDropped", check_keyboard_ime_badge(
            keyboard_src, kb_layout_src, keyboard_logic_src,
            app_src.replace('m_keyboard.SetPcImeState(kb::ParseImeMode(JsonString(m, "mode")), JsonString(m, "lang"));', "", 1),
            charset,
        )),
        ("app:imeStateOutlivesThePc", check_keyboard_ime_badge(
            keyboard_src, kb_layout_src, keyboard_logic_src,
            app_src.replace('    m_keyboard.SetPcImeState(kb::ImeMode::Unknown, "");\n', "", 1),
            charset,
        )),
        ("background_sleep_disconnect:oldCondition", check_background_sleep_disconnect(
            app_src.replace(
                "if (ShouldRunBackgroundDisconnect(elapsedNs, kSleepDisconnectNs, m_disconnectRequested, m_client.GetState())) {",
                "if (elapsedNs >= kSleepDisconnectNs &&\n"
                "        (!m_disconnectRequested || m_client.GetState() != StreamClient::State::Idle)) {",
                1),
            bgsleep_src,
        )),
        ("background_sleep_disconnect:failedRepeats", check_background_sleep_disconnect(
            app_src,
            bgsleep_src.replace(
                "return elapsedNs >= thresholdNs && (live || !disconnectRequested);",
                "return elapsedNs >= thresholdNs && (state != StreamClient::State::Idle || !disconnectRequested);",
                1),
        )),
        ("background_sleep_disconnect:waitingNotLive", check_background_sleep_disconnect(
            app_src,
            bgsleep_src.replace(" || state == StreamClient::State::WaitingApproval", "", 1),
        )),
        ("kb_r8:hoverStaysAfterRayLeaves", check_keyboard_round8_fixes(
            keyboard_src.replace("} else if (!p.pressed) {\n            s.hover = -1;",
                                 "} else if (!p.hovering && !p.pressed) {\n            s.hover = -1;", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:swipeThresholdDrifts", check_keyboard_round8_fixes(
            keyboard_src.replace("if (!kb::IsSwipeTrajectory(sw->keys.size(), length, kw)) {",
                                 "if (sw->keys.size() < 2 || length < kw * 1.3f) {", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:flickDigitsNotMinimal", check_keyboard_round8_fixes(
            keyboard_src,
            kb_layout_src.replace('if (lang.kana || lang.flick) layout = "minimal";', 'if (lang.kana) layout = "minimal";', 1),
            keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:tooltipUnclamped", check_keyboard_round8_fixes(
            keyboard_src.replace("const float bx = kb::ClampTooltipLeft((it.x0 + it.x1) / 2, w, m_W, 6.f);",
                                 "const float bx = (it.x0 + it.x1) / 2 - w / 2;", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:modLabelOverflows", check_keyboard_round8_fixes(
            keyboard_src.replace("FitFont(R, label, h * 0.26f, maxW)", "h * 0.26f", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:minimalFnLabelBlank", check_keyboard_round8_fixes(
            keyboard_src.replace('const std::string name = fnKnown ? d.FnName(k.act) : "F" + std::to_string(minimalFnVk - kVkF1 + 1);',
                                 "const std::string name = d.FnName(k.act);", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:swipeDirectVkSilent", check_keyboard_round8_fixes(
            keyboard_src.replace(
                '            } else if (DirectVkActive()) {\n'
                '                Flash("Swipe typing is off while typing to the PC directly");\n', "", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:swipeProbeParsesOnRenderThread", check_keyboard_round8_fixes(
            keyboard_src.replace(
                '                m_swipeProbe = true;\n                WarmSwipe();',
                '                if (SwipeLang().empty()) Flash("Swipe typing isn\'t available for " + lang.name + " yet");', 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:swipeProbeNoFlash", check_keyboard_round8_fixes(
            keyboard_src.replace('            if (!ok) Flash("Swipe typing isn\'t available for " + lang.name + " yet");',
                                 '            if (false) Flash("Swipe typing isn\'t available for " + lang.name + " yet");', 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:confChangeKeepsOldAccents", check_keyboard_round8_fixes(
            keyboard_src.replace("    if (langChanged) {  // a new language: the accent layer and the word being composed are of the old one\n"
                                 "        m_st.alt = -1;\n"
                                 "        m_swipeProbe = false;  // so is a swipe-availability probe that has not answered yet\n"
                                 "        ClearComposition();\n    }\n", "", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:langChangeKeepsSwipeProbe", check_keyboard_round8_fixes(
            keyboard_src.replace("        m_swipeProbe = false;  // so is a swipe-availability probe that has not answered yet\n", "", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:swipeLangWaitsForWarm", check_keyboard_round8_fixes(
            keyboard_src.replace("std::unique_lock<std::recursive_mutex> l(m_decoder->Lock(), std::try_to_lock);",
                                 "std::lock_guard<std::recursive_mutex> l(m_decoder->Lock());", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:swipeFlickNotSkipped", check_keyboard_round8_fixes(
            keyboard_src.replace('if (lang.kana || lang.romaji || !lang.ime.empty() || lang.flick) return "";',
                                 'if (lang.kana || lang.romaji || !lang.ime.empty()) return "";', 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:warmLoopIgnoresStop", check_keyboard_round8_fixes(
            keyboard_src.replace("more = m_warmWanted || m_warmStop;", "more = m_warmWanted;", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:warmDoneResultDropped", check_keyboard_round8_fixes(
            keyboard_src.replace("                m_warmDoneCode = code;\n                m_warmDoneOk = ok;\n", "", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:crossSlotReleasesOtherHand", check_keyboard_round8_fixes(
            keyboard_src.replace("    if (m_repeat && m_repeat->slot != sl) {\n"
                                 "        // a new key pressed: the old one stops repeating, like a real keyboard (its own slot\n"
                                 "        // stays as it is: what the other hand holds is its own)\n"
                                 "        m_repeat.reset();\n    }",
                                 "    if (m_repeat && m_repeat->slot != sl) {\n"
                                 "        const int o = m_repeat->slot;\n"
                                 "        if (o >= 0 && o < 2 && m_slots[o].swipe && !m_slots[o].swipe->held) m_repeat.reset();\n"
                                 "        else if (o >= 0 && o < 2) Release(o, now);\n"
                                 "        else m_repeat.reset();\n    }", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:repeatReadBeforePress", check_keyboard_round8_fixes(
            keyboard_src.replace(
                "        const std::string typedBefore = m_conf.hold == \"shift\" ? RepeatText(k) : std::string();\n"
                "        Press(k);\n"
                "        const std::string text = m_conf.hold == \"shift\" ? typedBefore : (modsBefore ? std::string() : RepeatText(k));",
                "        const std::string typedBefore = modsBefore ? std::string() : RepeatText(k);\n"
                "        Press(k);\n"
                "        const std::string text = typedBefore;", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:holdShiftReadsAfterPress", check_keyboard_round8_fixes(
            keyboard_src.replace(
                "        const std::string typedBefore = m_conf.hold == \"shift\" ? RepeatText(k) : std::string();\n"
                "        Press(k);\n"
                "        const std::string text = m_conf.hold == \"shift\" ? typedBefore : (modsBefore ? std::string() : RepeatText(k));",
                "        Press(k);\n"
                "        const std::string text = modsBefore ? std::string() : RepeatText(k);", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:repeatCaseNotUpdated", check_keyboard_round8_fixes(
            keyboard_src.replace("                    r->text = RepeatText(k);\n", "", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:heldReplaceLastCharStale", check_keyboard_round8_fixes(
            keyboard_src.replace("if (r->first || alt != r->text) m_lastChar", "if (alt != r->text) m_lastChar", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:repeatBranchLastCharStale", check_keyboard_round8_fixes(
            keyboard_src.replace(
                "                NoteWord(k, r->text);\n                m_lastChar = Length(r->text) == 1 ? r->text : \"\";\n                if (r->first) {",
                "                NoteWord(k, r->text);\n                if (r->first) {", 1).replace(
                "                    r->text = RepeatText(k);\n                }\n            } else {",
                "                    r->text = RepeatText(k);\n                }\n                m_lastChar = Length(r->text) == 1 ? r->text : \"\";\n            } else {", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:swipeProbeStuckOffPage", check_keyboard_round8_fixes(
            keyboard_src.replace("    if (keys.empty() && !m_swipeProbe) return;\n", "    if (keys.empty()) return;\n", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:swipeProbeIgnoresDirectVk", check_keyboard_round8_fixes(
            keyboard_src.replace(
                "        if (!m_st.swipe || DirectVkActive() || !m_decoder || lang.kana || lang.romaji || !lang.ime.empty() || lang.flick) {",
                "        if (!m_st.swipe || !m_decoder || lang.kana || lang.romaji || !lang.ime.empty() || lang.flick) {", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:updateWordsFlickProbe", check_keyboard_round8_fixes(
            keyboard_src.replace(
                "        if (lang.kana || lang.romaji || !lang.ime.empty() || lang.flick) {\n            m_wordsDue = false;\n            m_wordList = {m_curWord};",
                "        if (lang.kana || lang.romaji || !lang.ime.empty()) {\n            m_wordsDue = false;\n            m_wordList = {m_curWord};", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:updateWordsPreviewFlick", check_keyboard_round8_fixes(
            keyboard_src.replace("if (!lang.kana && !lang.romaji && lang.ime.empty() && !lang.flick) {",
                                 "if (!lang.kana && !lang.romaji && lang.ime.empty()) {", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:directVkHoldShiftDead", check_keyboard_round8_fixes(
            keyboard_src.replace('if (DirectVkActive() && m_conf.hold != "shift") return "";', 'if (DirectVkActive()) return "";', 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:holdShiftStealsCapsKey", check_keyboard_round8_fixes(
            keyboard_src.replace(" &&\n            !(g_kbCache.owner == this && g_kbCache.hasCapsKey)) {", ") {", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:insShiftNotConsumed", check_keyboard_round8_fixes(
            keyboard_src.replace("if ((k.ch || k.sym || k.ins) && m_st.shift) {", "if ((k.ch || k.sym) && m_st.shift) {", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:toastOverflows", check_keyboard_round8_fixes(
            keyboard_src.replace("FitFont(R, m_msg, f, w - pad * 2)", "f", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:gapMissesKeys", check_keyboard_round8_fixes(
            keyboard_src.replace("const float tol = m_gap * 0.55f;", "const float tol = 0.f;", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:voiceWallOfNoise", check_keyboard_round8_fixes(
            keyboard_src, kb_layout_src, keyboard_logic_src,
            kb_sound_src.replace("if (m_voices.size() < 8) m_voices.push_back({&m_clicks[i], 0});",
                                 "m_voices.push_back({&m_clicks[i], 0});", 1),
        )),
        ("kb_r8:ctrlAltDelBackOnBar", check_keyboard_round8_fixes(
            keyboard_src,
            kb_layout_src.replace("Row bar{minimal, full, advanced, Spacer(0.35f),",
                                  'Row bar{minimal, full, advanced, Spacer(0.35f), b("ctrl-alt-del", "ctrl-alt-del", "Ctrl+Alt+Del"),', 1),
            keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:holdShiftReplaceUsesPlainText", check_keyboard_round8_fixes(
            keyboard_src.replace("NoteWordReplaceLast(alt);", "TypeText(alt);", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:ghostWordHover", check_keyboard_round8_fixes(
            keyboard_src.replace("if (swiping || slot < 0 || slot >= int(m_wordList.size())) continue;", "", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:warmThreadLeaked", check_keyboard_round8_fixes(
            keyboard_src.replace("    if (m_warmThread.joinable()) m_warmThread.join();\n", "", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("kb_r8:tallPageOverlapsBar", check_keyboard_round8_fixes(
            keyboard_src.replace("const int layoutRows = std::max(refRows, int(rows.size()));",
                                 "const int layoutRows = refRows;", 1),
            kb_layout_src, keyboard_logic_src, kb_sound_src,
        )),
        ("ui_round8:pressCaptureProjection", check_ui_round8_fixes(
            screens_src, ui_src,
            window_src.replace("haveUv = ProjectContentUv(w, hands[h].origin, hands[h].dir, uv);", "haveUv = false;", 1),
            ui_renderer_src, text_wrap_src, window_hit_src, strings_src,
        )),
        ("ui_round8:wrapHeightLimit", check_ui_round8_fixes(
            screens_src, ui_src, window_src,
            ui_renderer_src.replace("text, r.w, lineHeight, r.h,", "text, r.w, lineHeight, 0.f,", 1),
            text_wrap_src, window_hit_src, strings_src,
        )),
        ("ui_round8:cylinderBackHalf", check_ui_round8_fixes(
            screens_src, ui_src, window_src, ui_renderer_src, text_wrap_src,
            window_hit_src.replace("if (z > R) continue;", "", 1), strings_src,
        )),
        ("ui_round8:sharedDisconnectArm", check_ui_round8_fixes(
            screens_src.replace("float g_disconnectArmedDock = -100.f;",
                                "float& g_disconnectArmedDock = g_disconnectArmedOverlay;", 1),
            ui_src, window_src, ui_renderer_src, text_wrap_src, window_hit_src, strings_src,
        )),
        ("ui_round8:troubleAutoSwitchRemoved", check_ui_round8_fixes(
            screens_src.replace(
                "    if (trouble && !wasTrouble) {\n        g_page = kComputers;\n        ResetComputersFlow();\n"
                "        ResetDisconnectArmed();\n        g_stopSteamVrArmed = -100.f;\n    }\n    wasTrouble = trouble;\n",
                "    wasTrouble = trouble;\n", 1),
            ui_src, window_src, ui_renderer_src, text_wrap_src, window_hit_src, strings_src,
        )),
        ("ui_round8:menuStatusStrip", check_ui_round8_fixes(
            screens_src.replace('Tr("stat.latency")', 'Tr("stat.latency-removed"', 1),
            ui_src, window_src, ui_renderer_src, text_wrap_src, window_hit_src, strings_src,
        )),
        ("ui_round8:flushOnHide", check_ui_round8_fixes(
            screens_src.replace("        app.ToggleWindow(\"home\");\n        if (!app.IsVisible(\"home\")) FlushPendingSaves(app);",
                                "        app.ToggleWindow(\"home\");\n", 1),
            ui_src, window_src, ui_renderer_src, text_wrap_src, window_hit_src, strings_src,
        )),
        ("ui_round8:toggleMenuRequestGames", check_ui_round8_fixes(
            screens_src.replace(
                '        if (!app.IsVisible("home") && g_page == kGames && Connected(app)) app.RequestGames();\n', "", 1),
            ui_src, window_src, ui_renderer_src, text_wrap_src, window_hit_src, strings_src,
        )),
        ("ui_round8:speechSelectedKey", check_ui_round8_fixes(
            screens_src, ui_src.replace('Tr("speech.selected")', 'Tr("speech.off")'),
            window_src, ui_renderer_src, text_wrap_src, window_hit_src, strings_src,
        )),
        ("ui_round8:ellipsisInventsSpace", check_ui_round8_fixes(
            screens_src, ui_src, window_src, ui_renderer_src,
            text_wrap_src.replace("if (addSpace && !all.empty()) all.push_back(' ');",
                                  "if (!all.empty()) all.push_back(' ');", 1),
            window_hit_src, strings_src,
        )),
        ("ui_round8:ellipsisKeepsDanglingSpace", check_ui_round8_fixes(
            screens_src, ui_src, window_src,
            ui_renderer_src.replace("while (bestCut > 0 && text[bestCut - 1] == ' ') --bestCut;", "", 1),
            text_wrap_src, window_hit_src, strings_src,
        )),
        ("ui_round8:chooseGameRemoved", check_ui_round8_fixes(
            screens_src.replace('if (b.Add(ui, "pc-steamvr"', 'if (b.Add(ui, "pc-games", Tr("btn.chooseGame"), ButtonStyle::Primary, true, "sports_esports")) ShowPage(app, kGames);\n        if (b.Add(ui, "pc-steamvr"', 1),
            ui_src, window_src, ui_renderer_src, text_wrap_src, window_hit_src, strings_src,
        )),
        ("ui_round8:pressClearedOnRelease", check_ui_round8_fixes(
            screens_src, ui_src,
            window_src.replace("if (m_pressHand >= 0 && (hands[m_pressHand].triggerReleased || !hands[m_pressHand].valid)) {", "if (false) {", 1),
            ui_renderer_src, text_wrap_src, window_hit_src, strings_src,
        )),
        ("ui_round8:flushOnVrOverlayClose", check_ui_round8_fixes(
            screens_src.replace('        app.ToggleWindow("vr-overlay", false);\n        FlushPendingSaves(app);\n',
                                '        app.ToggleWindow("vr-overlay", false);\n', 1),
            ui_src, window_src, ui_renderer_src, text_wrap_src, window_hit_src, strings_src,
        )),
        ("launching_vr:requires_running_state_only", check_launching_vr_frame_gate(
            app_src.replace(
                '        if (m_vrHasFrame && m_vrState != "error") {\n'
                '            if (m_vrState != "running") {\n'
                '                RC_LOGW("VR: entering Mode::Vr on decoded frame while vrState=%s", m_vrState.c_str());\n'
                '            }\n'
                '            EnterMode(Mode::Vr);\n'
                '        }',
                '        if (m_vrState == "running" && m_vrHasFrame) EnterMode(Mode::Vr);', 1),
        )),
        ("launching_vr:ignores_error_state", check_launching_vr_frame_gate(
            app_src.replace('if (m_vrHasFrame && m_vrState != "error") {', "if (m_vrHasFrame) {", 1),
        )),
        ("launching_vr:enter_mode_drops_diag_fields", check_launching_vr_frame_gate(
            app_src.replace(
                '    RC_LOGI("Mode %d -> %d (vrState=%s hasFrame=%d noPic=%.1fs modeTime=%.1fs)", int(m_mode), int(m),\n'
                '            m_vrState.c_str(), int(m_vrHasFrame), m_vrNoPicture, m_modeTime);',
                '    RC_LOGI("Mode %d -> %d", int(m_mode), int(m));', 1),
        )),
        ("launching_vr:latch_never_marks_has_frame", check_launching_vr_frame_gate(
            app_src.replace("            m_vrHasFrame = true;\n", "", 1),
        )),
        ("launching_vr:handle_control_drops_state_log", check_launching_vr_frame_gate(
            app_src.replace(
                '        if (m_vrState != prevVrState) {\n'
                '            RC_LOGI("VR state sync: %s -> %s (producer=%s, mode=%d, hasFrame=%d)", prevVrState.c_str(),\n'
                '                    m_vrState.c_str(), m_vrProducer.c_str(), int(m_mode), int(m_vrHasFrame));\n'
                '        }', "", 1),
        )),
        ("reconnect:window_back_to_20s", check_reconnect_recovery_policy(
            app_src, app_h_src,
            reconnect_policy_src.replace("kReconnectWindowSec = 60.f", "kReconnectWindowSec = 20.f", 1),
        )),
        ("reconnect:first_retry_delayed_again", check_reconnect_recovery_policy(
            app_src, app_h_src,
            reconnect_policy_src.replace("lastRetry = nowSec - kReconnectRetryIntervalSec;",
                                         "lastRetry = nowSec - 3.f;", 1),
        )),
        ("reconnect:ignores_inflight_attempt", check_reconnect_recovery_policy(
            app_src, app_h_src,
            reconnect_policy_src.replace("return ReconnectWindowOpen(retryUntil, nowSec) || autoConnecting;",
                                         "return ReconnectWindowOpen(retryUntil, nowSec);", 1),
        )),
        ("app:reconnect_does_not_mark_auto_connecting", check_reconnect_recovery_policy(
            app_src.replace("    m_reconnectAutoConnecting = (m_mode == Mode::Connecting);\n", "", 1),
            app_h_src, reconnect_policy_src,
        )),
        ("app:steamvr_launch_ignores_reconnecting", check_reconnect_recovery_policy(
            app_src.replace("const bool launchSteamVr = m_settings.autoLaunchSteamVr && !reconnecting;",
                            "const bool launchSteamVr = m_settings.autoLaunchSteamVr;", 1),
            app_h_src, reconnect_policy_src,
        )),
        ("app:lan_connect_keeps_stale_auto_flag", check_reconnect_recovery_policy(
            app_src.replace(
                "void App::ConnectLan(const DiscoveredPc& pc) {\n"
                "    m_reconnectAutoConnecting = false;  // ReconnectTick re-marks it only for auto-retry dispatches\n",
                "void App::ConnectLan(const DiscoveredPc& pc) {\n", 1),
            app_h_src, reconnect_policy_src,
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
