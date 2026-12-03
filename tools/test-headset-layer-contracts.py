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


def main() -> int:
    app_src = APP.read_text(encoding="utf-8")
    screens_src = SCREENS.read_text(encoding="utf-8")
    ui_src = UI.read_text(encoding="utf-8")
    window_src = WINDOW.read_text(encoding="utf-8")
    scene_src = SCENE.read_text(encoding="utf-8")
    sky_src = SKY.read_text(encoding="utf-8")
    xr_src = XR.read_text(encoding="utf-8")

    checks = [
        ("vr_layer_tracking", check_vr_layer_tracking(app_src)),
        ("vr_flush_before_release", check_vr_flush_before_release(app_src)),
        ("stats_canvas_exclusivity", check_stats_canvas_exclusivity(app_src, window_src)),
        ("cas_ext_y_clamp", check_cas_ext_y_clamp(scene_src)),
        ("sky_and_fov_hygiene", check_sky_and_fov_hygiene(app_src, sky_src, xr_src)),
        ("ui_below_eye_projection", check_ui_below_eye_projection(app_src, xr_src)),
        ("curved_ui_cylinder_layer", check_curved_ui_cylinder_layer(app_src)),
        ("stats_mode_persistence", check_stats_mode_persistence(app_src)),
        ("desktop_monitor_relayout", check_desktop_monitor_relayout(app_src)),
        ("ui_overlap_guards", check_ui_overlap_guards(screens_src, ui_src)),
        ("desktop_mouse_and_secondary_aim", check_desktop_mouse_and_secondary_aim(app_src)),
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
    ]
    for name, still_passed in mutations:
        if still_passed:
            print(f"FAIL: mutation '{name}' was not rejected")
            return 1

    print("PASS: headset layer, flush-before-release, stats exclusivity, curved UI cylinder, mode stats persistence, monitor relayout, UI overlap & scrollbar drag, desktop mouse click stabilizer & secondary aim, and cross-device XR contracts enforced; 19 regressions rejected")
    print("Scope: source contract only; OpenXR runtime and Adreno GPU execution were not run")
    return 0


if __name__ == "__main__":
    sys.exit(main())
