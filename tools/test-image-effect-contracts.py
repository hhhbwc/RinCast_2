"""Image-effect contract gate: the VR quality sliders must be measurably live in the shader.

Scope, stated precisely: this proves the GLSL effects respond to their uniforms and that every
uniform each VR program declares is actually bound at its draw site. It cannot prove the sliders
reach those uniforms — app.cpp's effectiveSharpen gate sits outside anything compiled offline, so
the three known ways a slider can be inert there are pinned as falsifiable REGISTER entries that
go red when the code or the copy underneath them changes.

The coordinate gate (test-shader-coordinate-pixels.py) renders the same chain but pins
uSharpen/uVibrance/uDarkGamma neutral to isolate UV maths; that neutralisation is exactly why an
inert slider never turned the old suite red. Every mutation here must turn at least one assertion
red, so a passing run also proves the assertions still bite. Compositor-side behaviour
(XR_FB_composition_layer_settings) is unreachable offline: real_device_verified=false.
"""
from __future__ import annotations

import argparse
import hashlib
import importlib.util
import json
import re
import subprocess
import sys
import traceback
from datetime import datetime, timezone
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parent.parent
SCENE = ROOT / "headset/app/src/main/cpp/gfx/scene.cpp"
APP = ROOT / "headset/app/src/main/cpp/app/app.cpp"
STRINGS = ROOT / "headset/app/src/main/cpp/app/strings.cpp"
BOUNDS = ROOT / "shared/include/rc/settings_bounds.h"
COORD_GATE = ROOT / "tools/test-shader-coordinate-pixels.py"

MAX_RIPPLE = 2.0e-3
TIGHT = 5.0e-4
DARK_GAMMA_DIRECTION = "lowers-luma"

CHUNK_KEY = {"grade": "kColorGradeFs", "cas": "kCasExtFs", "blit": "kBlitExtFs",
             "gsr": "kGsrFs", "blit_gsr": "kBlitExtGsrFs"}

GL_MUTATIONS = {
    "grade-noop": ("grade", "mediump vec3 ColorGrade(mediump vec3 g) {", "mediump vec3 ColorGrade(mediump vec3 g) { return g;"),
    "dark-sign-flip": ("grade", "float gamma = 1.0 + uDarkGamma * shadowWeight;",
                       "float gamma = 1.0 - uDarkGamma * shadowWeight;"),
    "dark-unweighted": ("grade", "float shadowWeight = (1.0 - luma) * (1.0 - luma);",
                        "float shadowWeight = 1.0;"),
    "vibrance-flat": ("grade", "float boost = 1.0 + uVibrance * (1.0 - sat);", "float boost = 1.0 + uVibrance;"),
    "vibrance-bypass": ("grade", "g = clamp(mix(vec3(luma), g, boost), 0.0, 1.0);",
                        "g = clamp(mix(vec3(luma), g, 1.0), 0.0, 1.0);"),
    "cas-strength-flat": ("cas", "float peak = -1.0 / mix(8.0, 5.0, strength);", "float peak = -1.0 / 8.0;"),
    "cas-early-return": ("cas", "if (strength <= 0.001 || stepUv.x <= 0.0 || stepUv.y <= 0.0) return e;",
                         "return e;"),
    "cas-magnitude-zero": ("blit", "vec3 g = ApplyCasExt(uv, uCrop, uInvTexSize, uSharpen * foveaWeight);",
                           "vec3 g = ApplyCasExt(uv, uCrop, uInvTexSize, 0.0);"),
    "grade-dropped": ("blit", "g = ColorGrade(g);", ""),
    "gsr-sharpen-hardcoded": ("gsr", "float sharpenScale = clamp(uSharpen, 0.0, 1.0) * 2.0;",
                              "float sharpenScale = 1.0;"),
    "blitextgsr-sharpen-hardcoded": ("blit_gsr", "float sharpenScale = clamp(uSharpen, 0.0, 1.0) * 2.0;",
                                     "float sharpenScale = 1.0;"),
    "blitextgsr-green-only-tap": (
        "blit_gsr",
        "return dot(texture(uTex, uv).rgb, vec3(0.2126, 0.7152, 0.0722));",
        "return texture(uTex, uv).g;",
    ),
    "blitextgsr-green-only-center": (
        "blit_gsr",
        "float c = dot(col, vec3(0.2126, 0.7152, 0.0722));",
        "float c = col.g;",
    ),
}

# Static mutations rewrite the parsed C++ text before the wiring checks run.
STATIC_MUTATIONS = {
    "drop-kept-sharpen-bind": ("scene", 'glUniform1f(m_kept.Uniform("uSharpen"), m_vrSharpen);', ""),
    "drop-gsr-sharpen-bind": ("scene", 'glUniform1f(m_gsr.Uniform("uSharpen"), m_vrSharpen);', ""),
    "drop-blitextgsr-sharpen-bind": ("scene", 'glUniform1f(m_blitExtGsr.Uniform("uSharpen"), m_vrSharpen);', ""),
    "drop-vibrance-bind": ("scene", 'glUniform1f(m_blitExt.Uniform("uVibrance"), vibrance);', ""),
    "gate-reintroduces-layer-settings": ("app", "const float effectiveSharpen = m_vrSharpenBitrateOk ? rawSharpen : 0.0f;",
                                         "const float effectiveSharpen = (!m_xr.LayerSettings() && m_vrSharpenBitrateOk) ? rawSharpen : 0.0f;"),
    "gate-reintroduces-upscale-block": ("app", "const float effectiveSharpen = m_vrSharpenBitrateOk ? rawSharpen : 0.0f;",
                                        "const float effectiveSharpen = (!m_vrUpscaled && m_vrSharpenBitrateOk) ? rawSharpen : 0.0f;"),
    "copy-renamed": ("strings", '{"vr.darkGamma", "Shadow depth"}', '{"vr.darkGamma", "Dark boost"}'),
    "copy-renamed-zh": ("strings", '{"vr.darkGamma", "暗部加深"}', '{"vr.darkGamma", "暗部增强"}'),
    "desktop-blit-uses-stereo": (
        "app",
        "m_scene.BlitExternalMono(fbo, texture.texture, sc.width, sc.height, texture.crop, texture.width, texture.height);",
        "m_scene.BlitExternal(fbo, texture.texture, sc.width, sc.height, texture.crop);",
    ),
    "desktop-blit-drops-flush": (
        "app",
        "m_scene.BlitExternalMono(fbo, texture.texture, sc.width, sc.height, texture.crop, texture.width, texture.height);\n"
        "                        glBindFramebuffer(GL_FRAMEBUFFER, 0);\n"
        "                        glFlush();",
        "m_scene.BlitExternalMono(fbo, texture.texture, sc.width, sc.height, texture.crop, texture.width, texture.height);",
    ),
    "keepvideo-drops-src-dims": (
        "app",
        "m_scene.KeepVideo(texture.texture, texture.crop, m_vrEyeWidth * 2, m_vrEyeHeight, foveation,\n"
        "                                               texture.width, texture.height);",
        "m_scene.KeepVideo(texture.texture, texture.crop, m_vrEyeWidth * 2, m_vrEyeHeight, foveation);",
    ),
    "cas-ext-scales-invsize-by-crop": (
        "scene",
        "ApplyCasExtAt(clamp(crop.xy + uv * crop.zw, lo, hi), lo, hi, invSize, strength);",
        "ApplyCasExtAt(clamp(crop.xy + uv * crop.zw, lo, hi), lo, hi, invSize * crop.zw, strength);",
    ),
    "ext-moved-scales-invtexsize-by-crop": (
        "scene",
        "ApplyCasExtAt(sampleUv, casLo, casHi, uInvTexSize, uSharpen * foveaWeight * damp)",
        "ApplyCasExtAt(sampleUv, casLo, casHi, uInvTexSize * uCrop.zw, uSharpen * foveaWeight * damp)",
    ),
    "kept-moved-cas-ignores-jump-damp": (
        "scene",
        "ApplyCas2D(uTex, vec2(uv.x, 1.0 - uv.y), uInvTexSize, uSharpen * foveaWeight * damp)",
        "ApplyCas2D(uTex, vec2(uv.x, 1.0 - uv.y), uInvTexSize, uSharpen * foveaWeight)",
    ),
    "ext-moved-cas-ignores-jump-damp": (
        "scene",
        "ApplyCasExtAt(sampleUv, casLo, casHi, uInvTexSize, uSharpen * foveaWeight * damp)",
        "ApplyCasExtAt(sampleUv, casLo, casHi, uInvTexSize, uSharpen * foveaWeight)",
    ),
    "drop-blitext-dither-offset-bind": (
        "scene",
        '    BindDitherOffset(m_blitExt);',
        '',
    ),
    "render-eyes-drops-scissor-reset": ("app", "glDisable(GL_SCISSOR_TEST);", "/* glDisable(GL_SCISSOR_TEST); */"),
    "render-eyes-drops-depth-mask": ("app", "glDepthMask(GL_TRUE);", "/* glDepthMask(GL_TRUE); */"),
    "render-eyes-drops-depth-invalidate": ("app", "glInvalidateFramebuffer(GL_FRAMEBUFFER, 1, &depthAttachment);", ""),
    "gsr-reverts-mediump": ("scene", "precision highp float;\nprecision highp int;", "precision mediump float;"),
    "blitextgsr-drops-awy-guard": (
        "scene",
        "float finalY = abs(aWY.x) > 1e-5 ? clamp(edgeSharpness * (aWY.y / aWY.x), minY, maxY) : c;",
        "float finalY = clamp(edgeSharpness * (aWY.y / aWY.x), minY, maxY);",
    ),
    "keepvideo-drops-vertical-inset": (
        "scene",
        "vec2(min(eyeMin, eyeMid), min(yMin, yMid))",
        "vec2(min(eyeMin, eyeMid), uCrop.y)",
    ),
    "latch-video-drops-idle-keyframe-poll": (
        "app",
        "if (dec && !dec->Failed() && dec->NeedsKeyframe()) {",
        "if (false) {",
    ),
}

VR_PROGRAMS = {
    "m_blitExt": "BlitExternal",
    "m_blitExtGsr": "BlitExternalUpscaled",
    "m_blitExtGamma": "KeepVideo",
    "m_gsr": "DrawKeptUpscaled",
    "m_kept": "DrawKept",
    "m_keptMoved": "DrawKeptMoved",
    "m_externalMoved": "DrawExternalMoved",
}

DARK_GAMMA_EXPECTED_LABELS = {
    "Shadow depth",
    "暗部加深",
    "Schattentiefe",
    "Sombras profundas",
    "Ombres profondes",
    "暗部を深く",
}

# Accepted debt register: all three prior image-effect debts have been fixed and retired.
REGISTER: list[dict] = []


def load_coordinate_gate():
    spec = importlib.util.spec_from_file_location("rincast_shader_coordinate_gate", COORD_GATE)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def chunk_map(text: str) -> dict[str, str]:
    return {name: body for name, body in re.findall(r'static const char\* (\w+) = R"\((.*?)\)";', text, re.S)}


def _compact(source: str) -> str:
    stripped = re.sub(r"//[^\n]*|/\*[\s\S]*?\*/", "", source)
    return re.sub(r"\s+", "", stripped)


def _extract_function(source: str, signature: str) -> str:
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


# ---------------------------------------------------------------------------
# fixtures: every row is identical, so the shader's vertical flip cannot matter and the
# CAS up/down taps read the centre value on all interior pixels.
# ---------------------------------------------------------------------------

def _gray(width: int, values: np.ndarray) -> np.ndarray:
    tex = np.zeros((8, width, 4), dtype=np.float32)
    tex[:, :, :3] = np.broadcast_to(values.astype(np.float32)[None, :, None], (8, width, 3))
    tex[:, :, 3] = 1.0
    return tex


def field(width: int, rgb: tuple[float, float, float]) -> np.ndarray:
    tex = np.zeros((8, width, 4), dtype=np.float32)
    tex[:, :, :3] = rgb
    tex[:, :, 3] = 1.0
    return tex


FIXTURES = {
    "neutral": (field(64, (0.5, 0.5, 0.5)), "flat mid gray"),
    "low-sat": (field(64, (0.52, 0.48, 0.5)), "near-neutral: where vibrance does most of its work"),
    "mid-sat": (field(64, (0.3, 0.6, 0.2)), "sat 0.4: boost must be 1 + v*(1-0.4)"),
    "full-sat": (field(64, (0.0, 1.0, 0.2)), "sat 1.0: vibrance must leave it bit-identical"),
    "dark-ramp": (_gray(64, np.linspace(0.02, 0.2, 64)), "shadow region: (1-luma)^2 weight is ~1 here"),
    "bright-ramp": (_gray(64, np.linspace(0.8, 0.98, 64)), "highlight region: weight <0.04, must stay put"),
    "edge": (_gray(64, np.where(np.arange(64) < 20, 0.35, 0.65)), "step edge mid-range, so overshoot "
              "cannot hide in the 0..1 clamp"),
}


def render(runner, program, texture, sharpen: float, vibrance: float, dark: float) -> np.ndarray:
    height, width = texture.shape[:2]
    gpu = runner.texture(width, height, texture)
    runner.set4f(program, "uRect", (0.0, 0.0, 1.0, 1.0))
    runner.set4f(program, "uCrop", (0.0, 0.0, 1.0, 1.0))
    runner.set1i(program, "uFoveated", 0)
    runner.set1i(program, "uFoveaDebug", 0)
    runner.set1i(program, "uTex", 0)
    runner.set2f(program, "uInvTexSize", 1.0 / width, 1.0 / height)
    runner.set1f(program, "uSharpen", sharpen)
    runner.set1f(program, "uVibrance", vibrance)
    runner.set1f(program, "uDarkGamma", dark)
    return runner.render(program, width, height, [(0, gpu)])[:, :, :3]


def chroma(image: np.ndarray) -> np.ndarray:
    return image.max(axis=2) - image.min(axis=2)


def check(results: list[dict], name: str, passed: bool, detail: str) -> None:
    results.append({"name": name, "passed": bool(passed), "detail": detail})


def run_effect_assertions(coord, runner, source: dict[str, str], limits: dict[str, float]) -> list[dict]:
    vertex = coord.desktop_vertex(source["kBlitVs"])
    chain = source["kColorGradeFs"] + source["kCasExtFs"] + source["kFoveateFs"] + source["kBlitExtFs"]
    program = runner.compile(vertex, coord.desktop_fragment(chain, True))
    out: list[dict] = []

    def draw(key: str, sharpen: float, vibrance: float, dark: float) -> np.ndarray:
        return render(runner, program, FIXTURES[key][0], sharpen, vibrance, dark)

    src = {key: FIXTURES[key][0][:, :, :3] for key in FIXTURES}
    v_max, d_max = limits["kVibranceMax"], limits["kDarkGammaMax"]

    base = draw("neutral", 0.0, 0.0, 0.0)
    edge_base = draw("edge", 0.0, 0.0, 0.0)
    check(out, "EFFECT-00-sliders-at-zero-are-neutral",
          max(float(np.abs(base - src["neutral"]).max()), float(np.abs(edge_base - src["edge"]).max())) < TIGHT,
          f"max_abs neutral-gray={float(np.abs(base - src['neutral']).max()):.6f} "
          f"edge={float(np.abs(edge_base - src['edge']).max()):.6f}")

    before = float(chroma(src["low-sat"]).mean())
    low = draw("low-sat", 0.0, v_max, 0.0)
    after = float(chroma(low).mean())
    want = before * (1.0 + v_max * (1.0 - before))
    check(out, "EFFECT-01-vibrance-scales-chroma", abs(after - want) < MAX_RIPPLE,
          f"low-sat chroma {before:.4f} -> {after:.4f}, hand-calculated {want:.4f}")

    steps = [0.0, 0.1, 0.25, v_max]
    ladder = [float(chroma(draw("low-sat", 0.0, value, 0.0)).mean()) for value in steps]
    monotone = all(b - a > 1e-4 for a, b in zip(ladder, ladder[1:]))
    check(out, "EFFECT-02-vibrance-monotone-in-slider", monotone and abs(ladder[0] - before) < TIGHT,
          f"chroma over uVibrance {steps} = {[round(value, 5) for value in ladder]}")

    mid = draw("mid-sat", 0.0, v_max, 0.0)
    mid_before = float(chroma(src["mid-sat"]).mean())
    mid_after = float(chroma(mid).mean())
    mid_want = mid_before * (1.0 + v_max * (1.0 - mid_before))
    check(out, "EFFECT-03-vibrance-mid-sat-exact", abs(mid_after - mid_want) < MAX_RIPPLE,
          f"sat {mid_before:.2f}: chroma {mid_after:.4f}, hand-calculated {mid_want:.4f}")

    dead = max(float(np.abs(draw("neutral", 0.0, v_max, 0.0) - src["neutral"]).max()),
               float(np.abs(draw("full-sat", 0.0, v_max, 0.0) - src["full-sat"]).max()))
    check(out, "EFFECT-04-vibrance-dead-on-gray-and-fully-saturated", dead < TIGHT,
          f"(1-sat) weighting must leave gray and sat=1 pixels untouched, max_abs={dead:.6f}")

    dark_mid = float(draw("neutral", 0.0, 0.0, d_max)[..., 0].mean())
    want_mid = 0.5 ** (1.0 + d_max * 0.25)
    check(out, "EFFECT-05-darkgamma-exact-on-gray", abs(dark_mid - want_mid) < MAX_RIPPLE,
          f"gray 0.5 -> {dark_mid:.5f}, hand-calculated {want_mid:.5f}")

    dark_out = draw("dark-ramp", 0.0, 0.0, d_max)[:, :, 0]
    bright_out = draw("bright-ramp", 0.0, 0.0, d_max)[:, :, 0]
    dark_delta = float(np.abs(dark_out - src["dark-ramp"][..., 0]).max())
    bright_delta = float(np.abs(bright_out - src["bright-ramp"][..., 0]).max())
    check(out, "EFFECT-06-darkgamma-is-shadow-weighted", dark_delta > 0.02 and bright_delta < 5e-3,
          f"max |delta| dark {dark_delta:.5f} vs bright {bright_delta:.5f}")
    sign = "lowers-luma" if float(np.mean(dark_out - src["dark-ramp"][..., 0])) < 0 else "raises-luma"
    check(out, "EFFECT-07-darkgamma-direction-matches-register", sign == DARK_GAMMA_DIRECTION,
          f"measured {sign}, register expects {DARK_GAMMA_DIRECTION}")

    edge_45 = draw("edge", 0.45, 0.0, 0.0)
    dark_side, bright_side = float(edge_45[4, 19, 0]), float(edge_45[4, 20, 0])
    check(out, "EFFECT-08-cas-overshoots-at-shipped-default",
          dark_side < 0.35 - 0.02 and bright_side > 0.65 + 0.02,
          f"uSharpen=0.45: dark {dark_side:.5f} (want <0.330), bright {bright_side:.5f} (want >0.670), "
          f"hand-calculated 0.29099 / 0.70931")

    edge_100 = draw("edge", 1.0, 0.0, 0.0)
    over_45 = (0.35 - dark_side) + (bright_side - 0.65)
    over_100 = (0.35 - float(edge_100[4, 19, 0])) + (float(edge_100[4, 20, 0]) - 0.65)
    check(out, "EFFECT-09-cas-magnitude-matters", over_100 > over_45 + 0.02,
          f"overshoot at 0.45 = {over_45:.5f}, at 1.0 = {over_100:.5f}; a slider that only toggles a "
          f"boolean fails here")

    flat = float(np.abs(draw("neutral", 1.0, 0.0, 0.0) - src["neutral"]).max())
    check(out, "EFFECT-10-cas-leaves-flat-fields-alone", flat < TIGHT,
          f"CAS must not be a brightness control, max_abs={flat:.6f}")

    both = draw("edge", 0.45, v_max * 0.54, d_max)
    check(out, "EFFECT-11-cas-and-colorgrade-compose",
          bool(np.isfinite(both).all()) and float(both[4, 19, 0]) < 0.35 - 0.01,
          f"CAS then ColorGrade must both stay live in one pass, dark edge={float(both[4, 19, 0]):.5f}")

    # GSR two-pass (kGsrFs) and single-pass (kBlitExtGsrFs) must both respond to uSharpen.
    gsr_chain = source["kColorGradeFs"] + source["kSgsrMathFs"] + source["kGsrFs"]
    gsr_prog = runner.compile(vertex, coord.desktop_fragment(gsr_chain, False))
    blit_gsr_chain = source["kColorGradeFs"] + source["kFoveateFs"] + source["kSgsrMathFs"] + source["kBlitExtGsrFs"]
    blit_gsr_prog = runner.compile(vertex, coord.desktop_fragment(blit_gsr_chain, True))

    edge_tex = FIXTURES["edge"][0]
    src_h, src_w = edge_tex.shape[:2]
    dst_w, dst_h = src_w * 2, src_h * 2
    gpu_edge = runner.texture(src_w, src_h, edge_tex)

    def draw_gsr(sharpen: float) -> np.ndarray:
        runner.set4f(gsr_prog, "uRect", (0.0, 0.0, 1.0, 1.0))
        runner.set4f(gsr_prog, "uViewport", (1.0 / src_w, 1.0 / src_h, float(src_w), float(src_h)))
        runner.set1i(gsr_prog, "uFoveated", 0)
        runner.set1i(gsr_prog, "uTex", 0)
        runner.set1f(gsr_prog, "uSharpen", sharpen)
        runner.set1f(gsr_prog, "uVibrance", 0.0)
        runner.set1f(gsr_prog, "uDarkGamma", 0.0)
        return runner.render(gsr_prog, dst_w, dst_h, [(0, gpu_edge)])[:, :, :3]

    def draw_blit_gsr(sharpen: float) -> np.ndarray:
        runner.set4f(blit_gsr_prog, "uRect", (0.0, 0.0, 1.0, 1.0))
        runner.set4f(blit_gsr_prog, "uCrop", (0.0, 0.0, 1.0, 1.0))
        runner.set1i(blit_gsr_prog, "uFoveated", 0)
        runner.set1i(blit_gsr_prog, "uFoveaDebug", 0)
        runner.set1i(blit_gsr_prog, "uTex", 0)
        runner.set2f(blit_gsr_prog, "uInvTexSize", 1.0 / src_w, 1.0 / src_h)
        runner.set1f(blit_gsr_prog, "uSharpen", sharpen)
        runner.set1f(blit_gsr_prog, "uVibrance", 0.0)
        runner.set1f(blit_gsr_prog, "uDarkGamma", 0.0)
        return runner.render(blit_gsr_prog, dst_w, dst_h, [(0, gpu_edge)])[:, :, :3]

    gsr_0, gsr_25, gsr_100 = draw_gsr(0.0), draw_gsr(0.25), draw_gsr(1.0)
    gsr_d25 = float(np.abs(gsr_25 - gsr_0).max())
    gsr_d100 = float(np.abs(gsr_100 - gsr_0).max())
    check(out, "EFFECT-12-gsr-sharpen-live-and-monotone",
          gsr_d25 > 0.01 and gsr_d100 > gsr_d25 + 0.01,
          f"kGsrFs max |delta vs 0|: at 0.25={gsr_d25:.5f}, at 1.0={gsr_d100:.5f}")

    bgsr_0, bgsr_25, bgsr_100 = draw_blit_gsr(0.0), draw_blit_gsr(0.25), draw_blit_gsr(1.0)
    bgsr_d25 = float(np.abs(bgsr_25 - bgsr_0).max())
    bgsr_d100 = float(np.abs(bgsr_100 - bgsr_0).max())
    check(out, "EFFECT-13-blitextgsr-sharpen-live-and-monotone",
          bgsr_d25 > 0.01 and bgsr_d100 > bgsr_d25 + 0.01,
          f"kBlitExtGsrFs max |delta vs 0|: at 0.25={bgsr_d25:.5f}, at 1.0={bgsr_d100:.5f}")

    # A2: green channel stays 0.5 everywhere (so a green-channel-only tap sees a flat field), while
    # Rec.709 luma steps from 0.382 (left) to 0.618 (right). True-luma SGSR must sharpen the luma
    # step (dark side darker, bright side brighter) and leave the flat far-left interior untouched.
    # Step sits at input x=8 (inside the left eye, away from the x=16 eye seam where SGSR clamps taps).
    equal_green = np.zeros((8, 32, 4), dtype=np.float32)
    equal_green[:, :8] = (0.10, 0.5, 0.05, 1.0)
    equal_green[:, 8:] = (0.90, 0.5, 0.95, 1.0)
    gpu_eg = runner.texture(32, 8, equal_green)

    def draw_eg_luma(sharpen: float) -> np.ndarray:
        runner.set4f(blit_gsr_prog, "uRect", (0.0, 0.0, 1.0, 1.0))
        runner.set4f(blit_gsr_prog, "uCrop", (0.0, 0.0, 1.0, 1.0))
        runner.set1i(blit_gsr_prog, "uFoveated", 0)
        runner.set1i(blit_gsr_prog, "uFoveaDebug", 0)
        runner.set1i(blit_gsr_prog, "uTex", 0)
        runner.set2f(blit_gsr_prog, "uInvTexSize", 1.0 / 32.0, 1.0 / 8.0)
        runner.set1f(blit_gsr_prog, "uSharpen", sharpen)
        runner.set1f(blit_gsr_prog, "uVibrance", 0.0)
        runner.set1f(blit_gsr_prog, "uDarkGamma", 0.0)
        rgb = runner.render(blit_gsr_prog, 64, 16, [(0, gpu_eg)])[:, :, :3]
        return rgb[:, :, 0] * 0.2126 + rgb[:, :, 1] * 0.7152 + rgb[:, :, 2] * 0.0722

    eg_0, eg_1 = draw_eg_luma(0.0), draw_eg_luma(1.0)
    left_drop = float(np.max(eg_0[:, 13:16] - eg_1[:, 13:16]))
    right_lift = float(np.max(eg_1[:, 16:19] - eg_0[:, 16:19]))
    flat_drift = float(np.max(np.abs(eg_1[:, 4:13] - eg_0[:, 4:13])))
    check(out, "EFFECT-14-blitextgsr-uses-rec709-luma-not-green",
          left_drop > 0.003 and right_lift > 0.003 and flat_drift < 1e-3,
          f"equal-green luma edge: dark-side drop={left_drop:.5f}, bright-side lift={right_lift:.5f}, "
          f"flat-interior drift={flat_drift:.6f}")
    return out


def parse_program_chunks(text: str) -> dict[str, set[str]]:
    named = {m.group(1): m.group(2) for m in re.finditer(r'const std::string (\w+) = ([^;]+);', text, re.S)}

    def resolve(expr: str, seen: frozenset[str]) -> set[str]:
        found: set[str] = set()
        for token in re.findall(r'\b\w+\b', expr):
            if re.fullmatch(r'k\w+Fs', token):
                found.add(token)
            elif token in named and token not in seen:
                found |= resolve(named[token], seen | {token})
        return found

    programs: dict[str, set[str]] = {}
    for match in re.finditer(r'm_(\w+)\.Build\(([^;]+)\)', text, re.S):
        program = f"m_{match.group(1)}"
        if program in VR_PROGRAMS:
            programs[program] = resolve(match.group(2), frozenset())
    return programs


def parse_bind_sites(text: str) -> list[tuple[str, str, set[str]]]:
    """One entry per (program, drawing method) call site instead of a union across sites: a second
    site that forgets a bind would silently inherit whatever the first site left behind."""
    sites: list[tuple[str, str, set[str]]] = []
    marks = [m.start() for m in re.finditer(r'^\w.*SceneRenderer::\w+\(', text, re.M)]
    for start, end in zip(marks, marks[1:] + [len(text)]):
        body, head = text[start:end], text[start:text.index("\n", start)]
        method = re.search(r'SceneRenderer::(\w+)', head)
        if not method:
            continue
        for program in VR_PROGRAMS:
            if f"{program}.Use()" not in body:
                continue
            names = set(re.findall(rf'{program}\.Uniform\("(\w+)"\)', body))
            if re.search(rf'SetFoveation\({program},', body):
                names |= {"uFoveated", "uFoveaStart", "uFoveaLayout", "uFoveaDebug"}
            sites.append((program, method.group(1), names))
    return sites


def declared_uniforms(source: dict[str, str], names: set[str]) -> set[str]:
    declared: set[str] = set()
    for name in names:
        declared |= set(re.findall(r'uniform\s+(?:highp |mediump |lowp )?\w+\s+(\w+)\s*(?:\[\s*\d+\s*\])?\s*;',
                                   source.get(name, "")))
    return declared


def run_wiring_checks(texts: dict[str, str], limits: dict[str, float]) -> tuple[list[dict], dict]:
    out: list[dict] = []
    scene = texts[str(SCENE)]
    source = chunk_map(scene)
    programs = parse_program_chunks(scene)
    sites = parse_bind_sites(scene)
    declared = {p: declared_uniforms(source, names) for p, names in programs.items()}

    gaps = [(p, m, sorted(declared[p] - bound)) for p, m, bound in sites if declared.get(p, set()) - bound]
    check(out, "WIRING-01-every-declared-uniform-is-bound-at-each-site", not gaps,
          f"declared-but-unbound: {gaps or 'none'}")

    never_built = sorted({p for p, _, _ in sites} - set(programs))
    # VR_PROGRAMS values are a claim, not a comment: the method that draws each program is checked.
    drawn_by: dict[str, set[str]] = {}
    for program, method, _ in sites:
        drawn_by.setdefault(program, set()).add(method)
    wrong_owner = sorted(p for p in VR_PROGRAMS if VR_PROGRAMS[p] not in drawn_by.get(p, set()))
    check(out, "WIRING-02-vr-output-programs-all-built-and-all-drawn",
          set(programs) == set(VR_PROGRAMS) and not never_built and not wrong_owner,
          f"built={sorted(programs)} drawn_by={{{', '.join(f'{p}:{sorted(m)}' for p, m in sorted(drawn_by.items()))}}} "
          f"never_built={never_built} unexpected_owner={wrong_owner}")

    grade_free = sorted(p for p, names in programs.items() if "kColorGradeFs" not in names)
    check(out, "WIRING-03-colorgrade-in-every-final-vr-pass", grade_free == ["m_blitExtGamma"],
          f"programs without kColorGradeFs: {grade_free} (only KeepVideo, the GSR intermediate, is allowed)")

    app_text = texts[str(APP)]
    eff_exprs = re.findall(r'const float effectiveSharpen = ([^;]+);', app_text, re.S)
    sharpen_unblocked = (
        len(eff_exprs) == 2
        and all(expr.strip() and "!m_vrUpscaled" not in expr and "!m_xr.LayerSettings()" not in expr for expr in eff_exprs)
        and "s.layerFlags = XR_COMPOSITION_LAYER_SETTINGS_NORMAL_SHARPENING_BIT_FB;" not in app_text
    )
    check(out, "WIRING-04-effective-sharpen-unblocked", sharpen_unblocked,
          f"effectiveSharpen ({len(eff_exprs)}/2 sites) must not be blocked by m_vrUpscaled/LayerSettings or duplicated by FB flag")

    dark_labels = [m.group(1) for m in re.finditer(r'\{"vr\.darkGamma",\s*"([^"]+)"\}', texts[str(STRINGS)])]
    bad_dark = [v for v in dark_labels if v not in DARK_GAMMA_EXPECTED_LABELS]
    check(out, "WIRING-05-darkgamma-copy-matches-direction", len(dark_labels) == 7 and not bad_dark,
          f"vr.darkGamma labels ({len(dark_labels)}/7): unexpected={bad_dark or 'none'}")

    latch_video = _compact(_extract_function(app_text, "void App::LatchVideo("))
    mon_idx = latch_video.find("if(w->layerBacked){")
    mon_block = latch_video[mon_idx:] if mon_idx >= 0 else ""
    mono_pos = mon_block.find(
        "m_scene.BlitExternalMono(fbo,texture.texture,sc.width,sc.height,texture.crop,texture.width,texture.height);"
    )
    flush_pos = mon_block.find("glBindFramebuffer(GL_FRAMEBUFFER,0);glFlush();", mono_pos if mono_pos >= 0 else 0)
    rel_pos = mon_block.find("m_xr.ReleaseImage(sc)", flush_pos if flush_pos >= 0 else 0)
    stereo_in_mon = "m_scene.BlitExternal(fbo,texture.texture,sc.width,sc.height" in mon_block
    check(out, "WIRING-06-desktop-monitor-mono-blit-and-flush",
          mono_pos >= 0 and not stereo_in_mon and flush_pos > mono_pos and rel_pos > flush_pos,
          f"monitor BlitExternalMono={mono_pos >= 0} stereo_leak={stereo_in_mon} "
          f"flush_before_release={flush_pos > mono_pos and rel_pos > flush_pos}")

    keep_with_src = latch_video.count(
        "m_scene.KeepVideo(texture.texture,texture.crop,m_vrEyeWidth*2,m_vrEyeHeight,foveation,texture.width,texture.height);"
    )
    keep_without_src = "m_scene.KeepVideo(texture.texture,texture.crop,m_vrEyeWidth*2,m_vrEyeHeight,foveation);" in latch_video
    cas_ext_chunk = _compact(source.get("kCasExtFs", ""))
    ext_moved_chunk = _compact(source.get("kExternalMovedFs", ""))
    cas_inv_ok = (
        "ApplyCasExtAt(clamp(crop.xy+uv*crop.zw,lo,hi),lo,hi,invSize,strength);" in cas_ext_chunk
        and "invSize*crop.zw" not in cas_ext_chunk
        and "invSize*uCrop.zw" not in cas_ext_chunk
    )
    moved_inv_ok = (
        "ApplyCasExtAt(sampleUv,casLo,casHi,uInvTexSize,uSharpen*foveaWeight*damp)" in ext_moved_chunk
        and "uInvTexSize*uCrop.zw" not in ext_moved_chunk
    )
    kept_moved_chunk = _compact(source.get("kKeptMovedFs", ""))
    cas_damp_ok = (
        "uSharpen*foveaWeight*damp" in kept_moved_chunk
        and moved_inv_ok
    )
    check(out, "WIRING-07-keepvideo-src-dims-and-cas-invsize",
          keep_with_src >= 2 and not keep_without_src and cas_inv_ok and moved_inv_ok and cas_damp_ok,
          f"KeepVideo(srcW,srcH)={keep_with_src} missing_src={keep_without_src} "
          f"ApplyCasExt_invSize_direct={cas_inv_ok} kExternalMovedFs_uInvTexSize_direct={moved_inv_ok}")

    render_eyes = _compact(_extract_function(app_text, "void App::RenderEyes("))
    scissor_pos = render_eyes.find("glDisable(GL_SCISSOR_TEST);")
    depth_mask_pos = render_eyes.find("glDepthMask(GL_TRUE);")
    clear_pos = render_eyes.find("glClear(GL_COLOR_BUFFER_BIT|GL_DEPTH_BUFFER_BIT);")
    invalidate_ok = "glInvalidateFramebuffer(GL_FRAMEBUFFER,1,&depthAttachment);" in render_eyes
    check(out, "WIRING-08-render-eyes-state-reset-and-depth-invalidate",
          scissor_pos >= 0 and depth_mask_pos >= 0 and clear_pos > scissor_pos and clear_pos > depth_mask_pos and invalidate_ok,
          f"scissor_before_clear={scissor_pos >= 0 and clear_pos > scissor_pos} "
          f"depthMask_before_clear={depth_mask_pos >= 0 and clear_pos > depth_mask_pos} "
          f"invalidate_depth={invalidate_ok}")

    gsr_src = _compact(source.get("kGsrFs", ""))
    blit_gsr_src = _compact(source.get("kBlitExtGsrFs", ""))
    gamma_src = _compact(source.get("kBlitExtGammaFs", ""))
    gsr_highp_ok = (
        "precisionhighpfloat;" in gsr_src
        and "precisionhighpint;" in gsr_src
        and "precisionmediumpfloat;" not in gsr_src
        and "floatfinalY=abs(aWY.x)>1e-5?clamp(edgeSharpness*(aWY.y/aWY.x),minY,maxY):color.w;" in gsr_src
    )
    blit_gsr_ok = (
        "precisionhighpint;" in blit_gsr_src
        and "floatfinalY=abs(aWY.x)>1e-5?clamp(edgeSharpness*(aWY.y/aWY.x),minY,maxY):c;" in blit_gsr_src
    )
    gamma_seam_ok = (
        "floatyMin=uCrop.y+halfTexel.y;" in gamma_src
        and "floatyMax=uCrop.y+uCrop.w-halfTexel.y;" in gamma_src
        and "floatyMid=uCrop.y+0.5*uCrop.w;" in gamma_src
        and "vec2(min(eyeMin,eyeMid),min(yMin,yMid))" in gamma_src
        and "vec2(max(eyeMax,eyeMid),max(yMax,yMid))" in gamma_src
    )
    check(out, "WIRING-09-gsr-precision-nan-and-keepvideo-vertical-seam",
          gsr_highp_ok and blit_gsr_ok and gamma_seam_ok,
          f"kGsrFs_highp_and_guard={gsr_highp_ok} kBlitExtGsrFs_int_and_guard={blit_gsr_ok} "
          f"kBlitExtGammaFs_vertical_inset={gamma_seam_ok}")

    latch_video = _compact(_extract_function(app_text, "void App::LatchVideo("))
    idle_poll_ok = (
        "if(dec&&!dec->Failed()&&dec->NeedsKeyframe()){" in latch_video
        and "m_refChainBroken[id]=true;" in latch_video
        and "m_client.RequestKeyframe(id);" in latch_video
    )
    check(out, "WIRING-10-latch-video-idle-keyframe-poll",
          idle_poll_ok,
          f"LatchVideo_polls_NeedsKeyframe_and_requests={idle_poll_ok}")

    luma_tap_ok = (
        "dot(texture(uTex,uv).rgb,vec3(0.2126,0.7152,0.0722))" in blit_gsr_src
        and "dot(col,vec3(0.2126,0.7152,0.0722))" in blit_gsr_src
    )
    dither_src_ok = (
        "uniform highp vec2 uDitherOffset;" in scene
        and "RcIgn(gl_FragCoord.xy + uDitherOffset)" in scene
        and "RcIgn(gl_FragCoord.xy + highp vec2(17.0, 59.0) + uDitherOffset)" in scene
    )
    dither_programs = [
        ("m_blitExt", "BlitExternal"), ("m_blitExtMono", "BlitExternalMono"),
        ("m_blitExtGsr", "BlitExternalUpscaled"), ("m_gsr", "DrawKeptUpscaled"),
        ("m_kept", "DrawKept"), ("m_keptMoved", "DrawKeptMoved"),
        ("m_externalMoved", "DrawExternalMoved"),
    ]
    missing_dither = []
    for prog, method in dither_programs:
        body = _extract_function(scene, f"SceneRenderer::{method}(")
        bind = f"BindDitherOffset({prog});"
        if scene.count(bind) != 1 or bind not in body:
            missing_dither.append(f"{prog}@{method}")
    check(out, "WIRING-11-cas-damp-gsr-luma-and-dither-offset",
          cas_damp_ok and luma_tap_ok and dither_src_ok and not missing_dither,
          f"cas_damp={cas_damp_ok} gsr_rec709={luma_tap_ok} dither_src={dither_src_ok} "
          f"missing_dither_bind={missing_dither or 'none'}")

    for entry in REGISTER:
        absent = [token for path, token in entry["text"] if token not in texts[str(path)]]
        check(out, f"REGISTER-live-{entry['id']}", not absent,
              f"debt entry no longer matches the code, so retire or restate it: missing {absent or 'none'}")
        if "labels" in entry:
            wrong = []
            for key, expected_text in entry["labels"].items():
                # Every locale, not just the first: renaming only the Chinese copy would otherwise pass.
                values = [m.group(1) for m in re.finditer(rf'\{{"{key}",\s*"([^"]+)"\}}', texts[str(STRINGS)])]
                if not values:
                    wrong.append(f"{key}=missing")
                wrong += [f"{key}={value}" for value in values if value not in expected_text]
            check(out, f"REGISTER-labels-{entry['id']}", not wrong,
                  f"copy text changed under this register entry: {wrong or 'none'}")

    check(out, "REGISTER-limits-match-what-was-tested",
          set(limits) == {"kVibranceMax", "kDarkGammaMax"} and all(0 < v <= 1 for v in limits.values()),
          f"bounds parsed from settings_bounds.h: {limits}")
    details = {
        "program_chunks": {p: sorted(names) for p, names in sorted(programs.items())},
        "bind_sites": [{"program": p, "method": m, "declared": sorted(declared.get(p, set())),
                        "bound": sorted(bound)} for p, m, bound in sites],
        "bind_gaps": [{"program": p, "method": m, "missing": missing} for p, m, missing in gaps],
    }
    return out, details


def parse_limits(text: str) -> dict[str, float]:
    limits = {}
    for name in ("kVibranceMax", "kDarkGammaMax"):
        match = re.search(rf'inline constexpr float {name} = ([0-9.]+)f;', text)
        if not match:
            raise RuntimeError(f"missing bound {name} in settings_bounds.h")
        limits[name] = float(match.group(1))
    return limits


def build_texts(mutations: list[str]) -> dict[str, str]:
    texts = {str(path): path.read_text(encoding="utf-8")
             for path in (SCENE, APP, STRINGS, BOUNDS)}
    for name in mutations:
        if name not in STATIC_MUTATIONS:
            continue
        target, needle, replacement = STATIC_MUTATIONS[name]
        path = {"scene": SCENE, "app": APP, "strings": STRINGS}[target]
        if needle not in texts[str(path)]:
            raise RuntimeError(f"mutation {name} requires the unmodified text: {needle[:48]}")
        texts[str(path)] = texts[str(path)].replace(needle, replacement)
    return texts


def mutated_source(mutations: list[str]) -> dict[str, str]:
    source = chunk_map(SCENE.read_text(encoding="utf-8"))
    for name in mutations:
        if name not in GL_MUTATIONS:
            continue
        chunk, needle, replacement = GL_MUTATIONS[name]
        key = CHUNK_KEY[chunk]
        if needle not in source[key]:
            raise RuntimeError(f"mutation {name} requires the unmodified {key}")
        source[key] = source[key].replace(needle, replacement)
    return source


def run_once(args, mutations: list[str], label: str, coord=None) -> tuple[int, Path]:
    if coord is None:
        coord = load_coordinate_gate()
    texts = build_texts(mutations)
    limits = parse_limits(texts[str(BOUNDS)])
    source = mutated_source(mutations)
    for name in ("kBlitVs", "kColorGradeFs", "kCasExtFs", "kFoveateFs", "kBlitExtFs",
                 "kSgsrMathFs", "kGsrFs", "kBlitExtGsrFs"):
        if name not in source:
            raise RuntimeError(f"missing shader chunk {name}")
    context = coord.WglContext()
    info = {"version": context.version, "renderer": context.renderer, "glsl": context.glsl}
    try:
        results = run_effect_assertions(coord, coord.GlRunner(context), source, limits)
    finally:
        context.close()
    wiring, details = run_wiring_checks(texts, limits)
    results += wiring
    passed = all(item["passed"] for item in results)
    report = {
        "verified_at_utc": datetime.now(timezone.utc).isoformat(),
        "status": "VERIFIED(host GL)" if passed else "FAILED",
        "label": label,
        "mutations": mutations,
        "sources": {path: hashlib.sha256(Path(path).read_bytes()).hexdigest() for path in texts},
        "gl_context": info,
        "fixtures": {key: f"{value[0].shape[1]}x{value[0].shape[0]} rows identical - {value[1]}"
                     for key, value in FIXTURES.items()},
        "hand_calculations": [
            "gray 0.5, uVibrance=0.5: sat=0 -> boost=1.48 -> mix(luma,g,1.48) stays 0.5 (gray invariant)",
            "low-sat (0.52,0.48,0.50): luma=0.48995, boost=1.48 -> chroma 0.04 -> 0.0592",
            "mid-sat (0.3,0.6,0.2): sat=0.4, boost=1.3 -> r 0.23780, g 0.62782, b 0.10770, chroma 0.52",
            "gray 0.5, uDarkGamma=0.35: weight=(1-0.5)^2=0.25, gamma=1.0875, 0.5^1.0875=0.470558",
            "luma 0.1: gamma=1.2835 -> 0.052054 (delta -0.048); luma 0.9: gamma=1.0035 -> 0.899671 (delta -0.0003)",
            "CAS edge 0.35|0.65, strength 0.45: amp=sqrt(0.5385)=0.7338, peak=-1/mix(8,5,0.45)=-0.15038, "
            "w=-0.11030 -> dark (0.35-0.18751)/0.55880=0.29099, bright (0.65-0.25369)/0.55880=0.70931",
            "CAS edge strength 1.0: peak=-0.2, w=-0.14676 -> 0.24337 / 0.75662 (monotone in magnitude)",
        ],
        "assertions": results,
        "wiring": details,
        "register": [{k: (v if k != "text" else [[str(p), t] for p, t in v]) for k, v in entry.items()}
                     for entry in REGISTER],
        "dark_gamma_direction": DARK_GAMMA_DIRECTION,
        "scope_note": "宿主 GL 上跑真实 GLES3 链（samplerExternalOES 换 sampler2D、ToLayer 注入恒等）。"
                      "XR_FB_composition_layer_settings 由运行时合成器实现，离线不可测。",
        "real_device_verified": False,
    }
    out_dir = (args.out if args.out.is_absolute() else ROOT / args.out).resolve()
    out_dir.parent.mkdir(parents=True, exist_ok=True)
    report_path = out_dir.with_name(f"{out_dir.stem}-{label}.json")
    report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
    for item in results:
        print(f"{'PASS' if item['passed'] else 'FAIL'} {item['name']} {item['detail']}")
    print(f"REPORT {report_path}")
    print(f"CONTEXT {info['version']} | {info['renderer']} | {info['glsl']}")
    return (0 if passed else 1), report_path


def selftest(args) -> int:
    import contextlib
    import io
    import traceback

    coord = load_coordinate_gate()
    code, path = run_once(args, [], "current", coord=coord)
    print(f"\nbaseline: {'GREEN' if code == 0 else 'RED'} ({path})\n")
    if code != 0:
        return code
    failures = []
    for name in sorted(list(GL_MUTATIONS) + list(STATIC_MUTATIONS)):
        out_buf = io.StringIO()
        err_buf = io.StringIO()
        caught = []
        try:
            with contextlib.redirect_stdout(out_buf), contextlib.redirect_stderr(err_buf):
                mut_code, _ = run_once(args, [name], f"mut-{name}", coord=coord)
            out_text = out_buf.getvalue()
            err_text = err_buf.getvalue()
            caught = [line.split()[1] for line in out_text.splitlines()
                      if line.startswith("FAIL ") and not line.startswith("FAIL current")]
            verdict = "CAUGHT" if mut_code == 1 else ("SURVIVED" if mut_code == 0 else "ERROR")
        except KeyboardInterrupt:
            raise
        except BaseException as exc:
            out_text = out_buf.getvalue()
            err_text = err_buf.getvalue() + "\n" + traceback.format_exc()
            verdict = "ERROR"
            if isinstance(exc, SystemExit):
                err_text += f"\nunexpected SystemExit({exc.code!r}) during in-process mutation"
        if verdict != "CAUGHT":
            failures.append((name, verdict, out_text[-400:], err_text[-400:]))
        print(f"{verdict:8} {name:28} killed_by={caught[:4] or 'none'}")
    if failures:
        for name, verdict, stdout, stderr in failures:
            print(f"\n{verdict} mutation {name}\n{stdout}\n{stderr}")
        return 1
    print(f"\nmutation matrix: {len(GL_MUTATIONS) + len(STATIC_MUTATIONS)}/{len(GL_MUTATIONS) + len(STATIC_MUTATIONS)} caught")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--mutate", action="append", default=[],
                        choices=sorted(list(GL_MUTATIONS) + list(STATIC_MUTATIONS)))
    parser.add_argument("--selftest", action="store_true",
                        help="run the baseline plus every mutation and require each to be caught")
    parser.add_argument("--label", default="current")
    parser.add_argument("--out", type=Path, default=ROOT / "build/evidence/image-effect-contracts.json")
    args = parser.parse_args()
    if args.selftest:
        return selftest(args)
    code, _ = run_once(args, args.mutate, args.label)
    return code


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as error:
        traceback.print_exc()
        print(f"ERROR {type(error).__name__}: {error}", file=sys.stderr)
        # R11 E11-03: 2 is the gate's SKIP code; a crash must read as FAIL.
        sys.exit(1)
