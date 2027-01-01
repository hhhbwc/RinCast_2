from __future__ import annotations

import argparse
import ctypes
import hashlib
import json
import math
import re
import struct
import subprocess
import sys
import traceback
import zlib
from datetime import datetime, timezone
from pathlib import Path

import numpy as np

ROOT = Path(__file__).resolve().parent.parent
SOURCE = ROOT / "headset/app/src/main/cpp/gfx/scene.cpp"

# Historical coordinate regressions that the checks below must reject. Kept in one list so
# --mutate and --selftest can never drift apart.
MUTATIONS = ["gsr-old", "gsr-wrong-taps", "gsr-old-column",
             "external-old", "external-no-seam",
             "external-one-half-seam", "external-no-mid-guard",
             "external-global-ufield", "kept-global-ufield",
             "moved-old-aniso-clamp", "moved-no-x2-clamp",
             "external-no-y-half-texel"]

# Mutations --mutate accepts but --selftest cannot assert as rejected: no fixture drives
# uCrop.z toward 0, so the clamp() eyeMid guard (min/max against eyeMid) is not observable
# here. Kept runnable above; excluded from the selftest with an explicit NOTE.
SELFTEST_NOT_ASSERTED = {
    "external-no-mid-guard": "no fixture drives uCrop.z toward 0, so eyeMin>eyeMax is never exercised",
}

FIXED_GSR_HELPER = """highp vec4 GatherEye(highp vec2 uv, float eye) {
    highp float width = uViewport.z;
    highp float lo = eye * 0.5 * width;
    highp float hi = lo + 0.5 * width;
    highp float footprint = uv.x * width - 0.5;
    highp float base = floor(footprint);
    base = clamp(base, lo, max(lo, hi - 2.0));
    vec4 g = textureGather(uTex, vec2((base + 1.0) / width, uv.y), 1);
    if (footprint < lo) return vec4(g.x, g.x, g.w, g.w);
    if (footprint >= hi - 1.0) return vec4(g.y, g.y, g.z, g.z);
    return g;
}"""
# Mutation: the A6 bug — left boundary picked the right gather column (g.z) and the
# gather coordinate sat exactly on a floor() discontinuity ((base+0.5)/width).
GSR_OLD_COLUMN_HELPER = """highp vec4 GatherEye(highp vec2 uv, float eye) {
    highp float width = uViewport.z;
    highp float lo = eye * 0.5 * width;
    highp float hi = lo + 0.5 * width;
    highp float footprint = uv.x * width - 0.5;
    highp float base = floor(footprint);
    base = clamp(base, lo, max(lo, hi - 2.0));
    vec4 g = textureGather(uTex, vec2((base + 0.5) / width, uv.y), 1);
    if (footprint < lo) return vec4(g.x, g.x, g.z, g.z);
    if (footprint >= hi - 1.0) return vec4(g.y, g.y, g.z, g.z);
    return g;
}"""
OLD_GSR_HELPER = """highp vec4 GatherEye(highp vec2 p, float eye) {
    highp float width = uViewport.z;
    highp float lo = eye * 0.5 * width;
    highp float hi = lo + 0.5 * width;
    highp float x = clamp(p.x, lo, hi - 1.0);
    vec4 g = textureGather(uTex, vec2(x, p.y) * uViewport.xy, 1);
    if (p.x < lo || p.x >= hi) return vec4(g.x);
    if (p.x == lo) g.zw = vec2(g.x);
    if (p.x == hi - 1.0) g.y = g.x;
    return g;
}"""
WRONG_TAP_HELPER = """highp vec4 GatherEye(highp vec2 uv, float eye) {
    highp float width = uViewport.z;
    highp float lo = eye * 0.5 * width;
    highp float hi = lo + 0.5 * width;
    highp float footprint = uv.x * width - 0.5;
    highp float base = floor(footprint);
    base = clamp(base, lo, hi - 2.0);
    vec4 g = textureGather(uTex, vec2((base + 0.5) / width, uv.y), 1);
    if (footprint < lo) return vec4(g.y, g.y, g.z, g.z);
    if (footprint >= hi - 1.0) return vec4(g.x, g.x, g.w, g.w);
    return g;
}"""
FIXED_GSR_STD = "float std = 2.181818 / max(sum, 1e-5);"
OLD_GSR_STD = "float std = 2.181818 / sum;"
FIXED_EXTERNAL_BOUNDS = """    float eyeMin = cropMin.x + eye * 1.5 * uHalfTexel.x;
    float eyeMax = cropMax.x - (1.0 - eye) * 1.5 * uHalfTexel.x;
    float eyeMid = 0.5 * (cropMin.x + cropMax.x);
    float yMin = uCrop.y + uHalfTexel.y;
    float yMax = uCrop.y + uCrop.w - uHalfTexel.y;
    float yMid = uCrop.y + 0.5 * uCrop.w;
    sampleUv.x = clamp(sampleUv.x, min(eyeMin, eyeMid), max(eyeMax, eyeMid));
    sampleUv.y = clamp(sampleUv.y, min(yMin, yMid), max(yMax, yMid));"""
OLD_EXTERNAL_BOUNDS = """    float eyeMin = max(cropMin.x, eye * 0.5 + uHalfTexel.x);
    float eyeMax = min(cropMax.x, 0.5 + eye * 0.5 - uHalfTexel.x);
    float eyeMid = 0.5 * (cropMin.x + cropMax.x);
    float yMin = uCrop.y + uHalfTexel.y;
    float yMax = uCrop.y + uCrop.w - uHalfTexel.y;
    float yMid = uCrop.y + 0.5 * uCrop.w;
    sampleUv.x = clamp(sampleUv.x, eyeMin, eyeMax);
    sampleUv.y = clamp(sampleUv.y, min(yMin, yMid), max(yMax, yMid));"""
NO_SEAM_BOUNDS = """    float eyeMin = cropMin.x;
    float eyeMax = cropMax.x;
    float eyeMid = 0.5 * (cropMin.x + cropMax.x);
    float yMin = uCrop.y + uHalfTexel.y;
    float yMax = uCrop.y + uCrop.w - uHalfTexel.y;
    float yMid = uCrop.y + 0.5 * uCrop.w;
    sampleUv.x = clamp(sampleUv.x, eyeMin, eyeMax);
    sampleUv.y = clamp(sampleUv.y, min(yMin, yMid), max(yMax, yMid));"""
# Mutation: A6's 1.0-halfTexel inner seam — green on the symmetric crop, red on the
# one-sided-padding fixture (25% left-eye bleed at the right eye's seam column).
ONE_HALF_SEAM_BOUNDS = """    float eyeMin = cropMin.x + eye * uHalfTexel.x;
    float eyeMax = cropMax.x - (1.0 - eye) * uHalfTexel.x;
    float eyeMid = 0.5 * (cropMin.x + cropMax.x);
    float yMin = uCrop.y + uHalfTexel.y;
    float yMax = uCrop.y + uCrop.w - uHalfTexel.y;
    float yMid = uCrop.y + 0.5 * uCrop.w;
    sampleUv.x = clamp(sampleUv.x, eyeMin, eyeMax);
    sampleUv.y = clamp(sampleUv.y, min(yMin, yMid), max(yMax, yMid));"""
NO_MID_GUARD_BOUNDS = """    float eyeMin = cropMin.x + eye * 1.5 * uHalfTexel.x;
    float eyeMax = cropMax.x - (1.0 - eye) * 1.5 * uHalfTexel.x;
    float eyeMid = 0.5 * (cropMin.x + cropMax.x);
    float yMin = uCrop.y + uHalfTexel.y;
    float yMax = uCrop.y + uCrop.w - uHalfTexel.y;
    float yMid = uCrop.y + 0.5 * uCrop.w;
    sampleUv.x = clamp(sampleUv.x, eyeMin, eyeMax);
    sampleUv.y = clamp(sampleUv.y, min(yMin, yMid), max(yMax, yMid));"""

FIXED_MOTION_UFIELD = "    vec2 motionUv = vec2(eye * 0.5 + (uv.x - eye * 0.5) * uField.x, uv.y * uField.y);"
GLOBAL_MOTION_UFIELD = "    vec2 motionUv = uv * uField;"
FIXED_ISOTROPIC_CLAMP = """    vec2 eyeDelta = vec2(delta.x * 2.0, delta.y);
    float dLen = length(eyeDelta);
    if (dLen > 0.05) delta *= (0.05 / dLen);"""
OLD_ANISOTROPIC_CLAMP = """    float dLen = length(delta);
    if (dLen > 0.025) delta *= (0.025 / dLen);"""
NO_X2_CLAMP = """    vec2 eyeDelta = vec2(delta.x, delta.y);
    float dLen = length(eyeDelta);
    if (dLen > 0.05) delta *= (0.05 / dLen);"""
FIXED_EXTERNAL_Y_CLAMP = "    sampleUv.y = clamp(sampleUv.y, min(yMin, yMid), max(yMax, yMid));"
OLD_EXTERNAL_Y_CLAMP = "    sampleUv.y = clamp(sampleUv.y, uCrop.y, uCrop.y + uCrop.w);"


def compact_glsl(body: str) -> str:
    return re.sub(r"\s+", "", body)


def extract_shaders() -> tuple[str, str, str, str, str, str, str]:
    text = SOURCE.read_text(encoding="utf-8")
    raw = {name: body for name, body in re.findall(r'static const char\* (\w+) = R"\((.*?)\)";', text, re.S)}
    for name in ("kBlitVs", "kFoveateFs", "kSgsrMathFs", "kGsrFs", "kBlitExtFs",
                 "kBlitExtGsrFs", "kExternalMovedFs", "kCas2DFs", "kKeptMovedFs"):
        if name not in raw:
            raise RuntimeError(f"missing shader {name}")
    foveate = raw.get("kColorGradeFs", "") + raw.get("kCasExtFs", "") + raw["kFoveateFs"]
    kept_moved = raw.get("kColorGradeFs", "") + raw["kCas2DFs"] + raw["kFoveateFs"] + raw["kKeptMovedFs"]
    return (
        raw["kBlitVs"],
        foveate,
        raw.get("kColorGradeFs", "") + raw["kSgsrMathFs"] + raw["kGsrFs"],
        raw.get("kColorGradeFs", "") + raw["kFoveateFs"] + raw["kSgsrMathFs"] + raw["kBlitExtGsrFs"],
        raw["kExternalMovedFs"],
        raw["kBlitExtFs"],
        kept_moved,
    )


def replace_checked(text: str, old: str, new: str, tag: str) -> str:
    # A raw replace that matches nothing would silently turn a mutation into a no-op
    # (the compact check above tolerates whitespace drift that str.replace does not).
    out = text.replace(old, new)
    if out == text:
        raise RuntimeError(f"{tag} mutation did not change source (stale raw anchor)")
    return out


def apply_mutations(gsr: str, external: str, kept: str, mutations: list[str]) -> tuple[str, str, str]:
    for mutation in mutations:
        if mutation == "gsr-old":
            if compact_glsl(FIXED_GSR_HELPER) not in compact_glsl(gsr):
                raise RuntimeError("gsr-old mutation requires the fixed GatherEye")
            gsr = gsr.replace(FIXED_GSR_HELPER, OLD_GSR_HELPER).replace(FIXED_GSR_STD, OLD_GSR_STD)
        elif mutation == "gsr-wrong-taps":
            if compact_glsl(FIXED_GSR_HELPER) not in compact_glsl(gsr):
                raise RuntimeError("gsr-wrong-taps mutation requires the fixed GatherEye")
            gsr = gsr.replace(FIXED_GSR_HELPER, WRONG_TAP_HELPER)
        elif mutation == "gsr-old-column":
            if compact_glsl(FIXED_GSR_HELPER) not in compact_glsl(gsr):
                raise RuntimeError("gsr-old-column mutation requires the fixed GatherEye")
            gsr = gsr.replace(FIXED_GSR_HELPER, GSR_OLD_COLUMN_HELPER)
        elif mutation == "external-old":
            external = replace_checked(external, FIXED_EXTERNAL_BOUNDS, OLD_EXTERNAL_BOUNDS, mutation)
        elif mutation == "external-no-seam":
            external = replace_checked(external, FIXED_EXTERNAL_BOUNDS, NO_SEAM_BOUNDS, mutation)
        elif mutation == "external-one-half-seam":
            external = replace_checked(external, FIXED_EXTERNAL_BOUNDS, ONE_HALF_SEAM_BOUNDS, mutation)
        elif mutation == "external-no-mid-guard":
            external = replace_checked(external, FIXED_EXTERNAL_BOUNDS, NO_MID_GUARD_BOUNDS, mutation)
        elif mutation == "external-global-ufield":
            if compact_glsl(FIXED_MOTION_UFIELD) not in compact_glsl(external):
                raise RuntimeError("external-global-ufield mutation requires per-eye motionUv")
            external = external.replace(FIXED_MOTION_UFIELD, GLOBAL_MOTION_UFIELD)
        elif mutation == "kept-global-ufield":
            if compact_glsl(FIXED_MOTION_UFIELD) not in compact_glsl(kept):
                raise RuntimeError("kept-global-ufield mutation requires per-eye motionUv")
            kept = kept.replace(FIXED_MOTION_UFIELD, GLOBAL_MOTION_UFIELD)
        elif mutation == "moved-old-aniso-clamp":
            if (compact_glsl(FIXED_ISOTROPIC_CLAMP) not in compact_glsl(external) or
                    compact_glsl(FIXED_ISOTROPIC_CLAMP) not in compact_glsl(kept)):
                raise RuntimeError("moved-old-aniso-clamp mutation requires isotropic eyeDelta clamp")
            external = external.replace(FIXED_ISOTROPIC_CLAMP, OLD_ANISOTROPIC_CLAMP)
            kept = kept.replace(FIXED_ISOTROPIC_CLAMP, OLD_ANISOTROPIC_CLAMP)
        elif mutation == "moved-no-x2-clamp":
            if (compact_glsl(FIXED_ISOTROPIC_CLAMP) not in compact_glsl(external) or
                    compact_glsl(FIXED_ISOTROPIC_CLAMP) not in compact_glsl(kept)):
                raise RuntimeError("moved-no-x2-clamp mutation requires isotropic eyeDelta clamp")
            external = external.replace(FIXED_ISOTROPIC_CLAMP, NO_X2_CLAMP)
            kept = kept.replace(FIXED_ISOTROPIC_CLAMP, NO_X2_CLAMP)
        elif mutation == "external-no-y-half-texel":
            if compact_glsl(FIXED_EXTERNAL_Y_CLAMP) not in compact_glsl(external):
                raise RuntimeError("external-no-y-half-texel mutation requires half-texel y clamp")
            external = external.replace(FIXED_EXTERNAL_Y_CLAMP, OLD_EXTERNAL_Y_CLAMP)
        else:
            raise RuntimeError(f"unknown mutation {mutation}")
    return gsr, external, kept


def desktop_vertex(raw: str) -> str:
    return "#version 400 core\n" + raw


def desktop_fragment(raw: str, external: bool) -> str:
    body = re.sub(r"^\s*precision\s+(?:lowp|mediump|highp)\s+(?:float|int)\s*;\s*$", "", raw, flags=re.M)
    body = re.sub(r"\b(?:lowp|mediump|highp)\s+", "", body)
    if external:
        body = body.replace("samplerExternalOES", "sampler2D")
        body = re.sub(r"^\s*#extension[^\n]*\n", "", body, flags=re.M)
    return "#version 400 core\nvec3 ToLayer(vec3 g) { return g; }\n" + body


class PixelFormatDescriptor(ctypes.Structure):
    _fields_ = [
        ("nSize", ctypes.c_uint16), ("nVersion", ctypes.c_uint16), ("dwFlags", ctypes.c_uint32),
        ("iPixelType", ctypes.c_uint8), ("cColorBits", ctypes.c_uint8), ("cRedBits", ctypes.c_uint8),
        ("cRedShift", ctypes.c_uint8), ("cGreenBits", ctypes.c_uint8), ("cGreenShift", ctypes.c_uint8),
        ("cBlueBits", ctypes.c_uint8), ("cBlueShift", ctypes.c_uint8), ("cAlphaBits", ctypes.c_uint8),
        ("cAlphaShift", ctypes.c_uint8), ("cAccumBits", ctypes.c_uint8), ("cAccumRedBits", ctypes.c_uint8),
        ("cAccumGreenBits", ctypes.c_uint8), ("cAccumBlueBits", ctypes.c_uint8),
        ("cAccumAlphaBits", ctypes.c_uint8), ("cDepthBits", ctypes.c_uint8),
        ("cStencilBits", ctypes.c_uint8), ("cAuxBuffers", ctypes.c_uint8),
        ("iLayerType", ctypes.c_uint8), ("bReserved", ctypes.c_uint8),
        ("dwLayerMask", ctypes.c_uint32), ("dwVisibleMask", ctypes.c_uint32),
        ("dwDamageMask", ctypes.c_uint32),
    ]


class WglContext:
    def __init__(self) -> None:
        self.user32 = ctypes.WinDLL("user32", use_last_error=True)
        self.kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        self.gdi32 = ctypes.WinDLL("gdi32", use_last_error=True)
        self.opengl32 = ctypes.WinDLL("opengl32", use_last_error=True)
        void = ctypes.c_void_p
        self.user32.CreateWindowExW.argtypes = [ctypes.c_uint32, ctypes.c_wchar_p, ctypes.c_wchar_p,
                                                ctypes.c_uint32, ctypes.c_int, ctypes.c_int, ctypes.c_int,
                                                ctypes.c_int, void, void, void, void]
        self.user32.CreateWindowExW.restype = void
        self.user32.GetDC.argtypes = [void]
        self.user32.GetDC.restype = void
        self.user32.ReleaseDC.argtypes = [void, void]
        self.user32.DestroyWindow.argtypes = [void]
        self.kernel32.GetModuleHandleW.argtypes = [ctypes.c_wchar_p]
        self.kernel32.GetModuleHandleW.restype = void
        self.gdi32.ChoosePixelFormat.argtypes = [void, ctypes.POINTER(PixelFormatDescriptor)]
        self.gdi32.ChoosePixelFormat.restype = ctypes.c_int
        self.gdi32.SetPixelFormat.argtypes = [void, ctypes.c_int, ctypes.POINTER(PixelFormatDescriptor)]
        self.gdi32.SetPixelFormat.restype = ctypes.c_int
        self.opengl32.wglCreateContext.argtypes = [void]
        self.opengl32.wglCreateContext.restype = void
        self.opengl32.wglMakeCurrent.argtypes = [void, void]
        self.opengl32.wglMakeCurrent.restype = ctypes.c_int
        self.opengl32.wglDeleteContext.argtypes = [void]
        self.opengl32.wglGetProcAddress.argtypes = [ctypes.c_char_p]
        self.opengl32.wglGetProcAddress.restype = void
        self.hwnd = self.user32.CreateWindowExW(0, "STATIC", "RinCast shader pixel proof", 0x80000000,
                                                 0, 0, 64, 64, None, None,
                                                 self.kernel32.GetModuleHandleW(None), None)
        if not self.hwnd:
            raise RuntimeError(f"CreateWindowExW failed: {ctypes.get_last_error()}")
        self.dc = self.user32.GetDC(self.hwnd)
        if not self.dc:
            self.close()
            raise RuntimeError(f"GetDC failed: {ctypes.get_last_error()}")
        pfd = PixelFormatDescriptor()
        pfd.nSize = ctypes.sizeof(pfd)
        pfd.nVersion = 1
        pfd.dwFlags = 0x00000004 | 0x00000020 | 0x00000001
        pfd.iPixelType = 0
        pfd.cColorBits = 24
        pfd.cAlphaBits = 8
        fmt = self.gdi32.ChoosePixelFormat(self.dc, ctypes.byref(pfd))
        if not fmt or not self.gdi32.SetPixelFormat(self.dc, fmt, ctypes.byref(pfd)):
            self.close()
            raise RuntimeError(f"pixel format failed: {ctypes.get_last_error()}")
        self.context = self.opengl32.wglCreateContext(self.dc)
        if not self.context or not self.opengl32.wglMakeCurrent(self.dc, self.context):
            self.close()
            raise RuntimeError(f"WGL context failed: {ctypes.get_last_error()}")
        self.functions = {}
        self.version = self.call("glGetString", ctypes.c_char_p, ctypes.c_uint)(0x1F02).decode()
        self.renderer = self.call("glGetString", ctypes.c_char_p, ctypes.c_uint)(0x1F01).decode()
        self.glsl = self.call("glGetString", ctypes.c_char_p, ctypes.c_uint)(0x8B8C).decode()

    def call(self, name: str, restype, *argtypes):
        if name not in self.functions:
            address = self.opengl32.wglGetProcAddress(name.encode("ascii"))
            if address:
                self.functions[name] = ctypes.cast(address, ctypes.WINFUNCTYPE(restype, *argtypes))
            else:
                function = getattr(self.opengl32, name)
                function.restype = restype
                function.argtypes = list(argtypes)
                self.functions[name] = function
        return self.functions[name]

    def close(self) -> None:
        if getattr(self, "context", None):
            self.opengl32.wglMakeCurrent(None, None)
            self.opengl32.wglDeleteContext(self.context)
            self.context = None
        if getattr(self, "dc", None):
            self.user32.ReleaseDC(self.hwnd, self.dc)
            self.dc = None
        if getattr(self, "hwnd", None):
            self.user32.DestroyWindow(self.hwnd)
            self.hwnd = None


class GlRunner:
    def __init__(self, context: WglContext) -> None:
        self.gl = context.call
        self.vertex_array = ctypes.c_uint()
        self.gl("glGenVertexArrays", None, ctypes.c_int, ctypes.POINTER(ctypes.c_uint))(1, ctypes.byref(self.vertex_array))
        self.gl("glBindVertexArray", None, ctypes.c_uint)(self.vertex_array.value)
        self.gl("glDisable", None, ctypes.c_uint)(0x8DB9)
        self.gl("glPixelStorei", None, ctypes.c_uint, ctypes.c_int)(0x0CF5, 1)

    def compile(self, vertex: str, fragment: str) -> int:
        gl = self.gl
        shaders = []
        program = gl("glCreateProgram", ctypes.c_uint)()
        try:
            for kind, source in ((0x8B31, vertex), (0x8B30, fragment)):
                shader = gl("glCreateShader", ctypes.c_uint, ctypes.c_uint)(kind)
                shaders.append(shader)
                data = ctypes.c_char_p(source.encode("utf-8"))
                gl("glShaderSource", None, ctypes.c_uint, ctypes.c_int, ctypes.POINTER(ctypes.c_char_p),
                   ctypes.POINTER(ctypes.c_int))(shader, 1, ctypes.byref(data), None)
                gl("glCompileShader", None, ctypes.c_uint)(shader)
                status = ctypes.c_int()
                gl("glGetShaderiv", None, ctypes.c_uint, ctypes.c_uint, ctypes.POINTER(ctypes.c_int))(
                    shader, 0x8B81, ctypes.byref(status))
                if status.value != 1:
                    raise RuntimeError(self.info_log(shader, 0x8B84, 0x8B01))
                gl("glAttachShader", None, ctypes.c_uint, ctypes.c_uint)(program, shader)
            gl("glLinkProgram", None, ctypes.c_uint)(program)
            status = ctypes.c_int()
            gl("glGetProgramiv", None, ctypes.c_uint, ctypes.c_uint, ctypes.POINTER(ctypes.c_int))(
                program, 0x8B82, ctypes.byref(status))
            if status.value != 1:
                raise RuntimeError(self.info_log(program, 0x8B84, 0x8B01))
            error = gl("glGetError", ctypes.c_uint)()
            if error:
                raise RuntimeError(f"OpenGL program setup error 0x{error:x}")
            return program
        finally:
            for shader in shaders:
                gl("glDeleteShader", None, ctypes.c_uint)(shader)

    def info_log(self, obj: int, size_enum: int, log_enum: int) -> str:
        length = ctypes.c_int()
        self.gl("glGetShaderiv" if size_enum == 0x8B84 else "glGetProgramiv", None, ctypes.c_uint,
                ctypes.c_uint, ctypes.POINTER(ctypes.c_int))(obj, size_enum, ctypes.byref(length))
        if length.value <= 1:
            return "shader/program info log unavailable"
        buffer = ctypes.create_string_buffer(length.value)
        self.gl("glGetShaderInfoLog" if size_enum == 0x8B84 else "glGetProgramInfoLog", None, ctypes.c_uint,
                ctypes.c_int, ctypes.POINTER(ctypes.c_size_t), ctypes.c_char_p)(obj, length.value, None, buffer)
        return buffer.value.decode("utf-8", errors="replace")

    def uniform_location(self, program: int, name: str) -> int:
        self.gl("glUseProgram", None, ctypes.c_uint)(program)
        return self.gl("glGetUniformLocation", ctypes.c_int, ctypes.c_uint, ctypes.c_char_p)(program, name.encode())

    def set1i(self, program: int, name: str, value: int) -> None:
        location = self.uniform_location(program, name)
        if location >= 0:
            self.gl("glUniform1i", None, ctypes.c_int, ctypes.c_int)(location, value)

    def set1f(self, program: int, name: str, value: float) -> None:
        location = self.uniform_location(program, name)
        if location >= 0:
            self.gl("glUniform1f", None, ctypes.c_int, ctypes.c_float)(location, value)

    def set2f(self, program: int, name: str, x: float, y: float) -> None:
        location = self.uniform_location(program, name)
        if location >= 0:
            self.gl("glUniform2f", None, ctypes.c_int, ctypes.c_float, ctypes.c_float)(location, x, y)

    def set4f(self, program: int, name: str, values: tuple[float, float, float, float]) -> None:
        location = self.uniform_location(program, name)
        if location >= 0:
            self.gl("glUniform4f", None, ctypes.c_int, ctypes.c_float, ctypes.c_float, ctypes.c_float,
                    ctypes.c_float)(location, *values)

    def texture(self, width: int, height: int, data: np.ndarray) -> int:
        texture = ctypes.c_uint()
        self.gl("glGenTextures", None, ctypes.c_int, ctypes.POINTER(ctypes.c_uint))(1, ctypes.byref(texture))
        error = self.gl("glGetError", ctypes.c_uint)()
        if error:
            raise RuntimeError(f"OpenGL texture generation error 0x{error:x}")
        self.gl("glBindTexture", None, ctypes.c_uint, ctypes.c_uint)(0x0DE1, texture.value)
        error = self.gl("glGetError", ctypes.c_uint)()
        if error:
            raise RuntimeError(f"OpenGL texture bind error 0x{error:x}: texture={texture.value}")
        for name, value in ((0x2801, 0x2601), (0x2800, 0x2601), (0x2802, 0x812F), (0x2803, 0x812F)):
            self.gl("glTexParameteri", None, ctypes.c_uint, ctypes.c_uint, ctypes.c_int)(0x0DE1, name, value)
            error = self.gl("glGetError", ctypes.c_uint)()
            if error:
                raise RuntimeError(f"OpenGL texture parameter 0x{name:x} error 0x{error:x}")
        self.gl("glTexImage2D", None, ctypes.c_uint, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
                ctypes.c_int, ctypes.c_uint, ctypes.c_uint, ctypes.c_void_p)(0x0DE1, 0, 0x8814, width, height, 0, 0x1908,
                                                              0x1406, data.ctypes.data)
        error = self.gl("glGetError", ctypes.c_uint)()
        if error:
            raise RuntimeError(f"OpenGL texture upload error 0x{error:x}")
        return texture.value

    def texture_rg8(self, width: int, height: int, data: np.ndarray) -> int:
        rg = np.ascontiguousarray(data, dtype=np.uint8)
        texture = ctypes.c_uint()
        self.gl("glGenTextures", None, ctypes.c_int, ctypes.POINTER(ctypes.c_uint))(1, ctypes.byref(texture))
        error = self.gl("glGetError", ctypes.c_uint)()
        if error:
            raise RuntimeError(f"OpenGL RG8 texture generation error 0x{error:x}")
        self.gl("glBindTexture", None, ctypes.c_uint, ctypes.c_uint)(0x0DE1, texture.value)
        for name, value in ((0x2801, 0x2601), (0x2800, 0x2601), (0x2802, 0x812F), (0x2803, 0x812F)):
            self.gl("glTexParameteri", None, ctypes.c_uint, ctypes.c_uint, ctypes.c_int)(0x0DE1, name, value)
        self.gl("glTexImage2D", None, ctypes.c_uint, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
                ctypes.c_int, ctypes.c_uint, ctypes.c_uint, ctypes.c_void_p)(
            0x0DE1, 0, 0x822B, width, height, 0, 0x8227, 0x1401, rg.ctypes.data)
        error = self.gl("glGetError", ctypes.c_uint)()
        if error:
            raise RuntimeError(f"OpenGL RG8 texture upload error 0x{error:x}")
        return texture.value

    def render(self, program: int, width: int, height: int, textures: list[tuple[int, int]]) -> np.ndarray:
        gl = self.gl

        def check(stage: str) -> None:
            error = gl("glGetError", ctypes.c_uint)()
            if error:
                raise RuntimeError(f"OpenGL {stage} error 0x{error:x}")

        check("entry")
        target = ctypes.c_uint()
        gl("glGenTextures", None, ctypes.c_int, ctypes.POINTER(ctypes.c_uint))(1, ctypes.byref(target))
        gl("glBindTexture", None, ctypes.c_uint, ctypes.c_uint)(0x0DE1, target.value)
        gl("glTexParameteri", None, ctypes.c_uint, ctypes.c_uint, ctypes.c_int)(0x0DE1, 0x2801, 0x2600)
        gl("glTexParameteri", None, ctypes.c_uint, ctypes.c_uint, ctypes.c_int)(0x0DE1, 0x2800, 0x2600)
        gl("glTexImage2D", None, ctypes.c_uint, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int,
                ctypes.c_int, ctypes.c_uint, ctypes.c_uint, ctypes.c_void_p)(0x0DE1, 0, 0x8814, width, height, 0, 0x1908,
                                                              0x1406, None)
        framebuffer = ctypes.c_uint()
        gl("glGenFramebuffers", None, ctypes.c_int, ctypes.POINTER(ctypes.c_uint))(1, ctypes.byref(framebuffer))
        gl("glBindFramebuffer", None, ctypes.c_uint, ctypes.c_uint)(0x8D40, framebuffer.value)
        gl("glFramebufferTexture2D", None, ctypes.c_uint, ctypes.c_uint, ctypes.c_uint, ctypes.c_uint,
                ctypes.c_int)(0x8D40, 0x8CE0, 0x0DE1, target.value, 0)
        status = gl("glCheckFramebufferStatus", ctypes.c_uint, ctypes.c_uint)(0x8D40)
        check("framebuffer-attachment")
        if status != 0x8CD5:
            raise RuntimeError(f"framebuffer incomplete: 0x{status:x}")
        gl("glViewport", None, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int)(0, 0, width, height)
        gl("glClearColor", None, ctypes.c_float, ctypes.c_float, ctypes.c_float, ctypes.c_float)(0, 0, 0, 0)
        gl("glClear", None, ctypes.c_uint)(0x4000)
        check("clear")
        gl("glUseProgram", None, ctypes.c_uint)(program)
        check("use-program")
        for unit, texture in textures:
            gl("glActiveTexture", None, ctypes.c_uint)(0x84C0 + unit)
            gl("glBindTexture", None, ctypes.c_uint, ctypes.c_uint)(0x0DE1, texture)
            check(f"bind-texture-{unit}")
        gl("glBindVertexArray", None, ctypes.c_uint)(self.vertex_array.value)
        check("bind-vao")
        gl("glDrawArrays", None, ctypes.c_uint, ctypes.c_int, ctypes.c_int)(0x0004, 0, 3)
        check("draw")
        gl("glFinish", None)()
        pixels = np.empty((height, width, 4), dtype=np.float32)
        gl("glReadPixels", None, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_int, ctypes.c_uint,
                ctypes.c_uint, ctypes.c_void_p)(0, 0, width, height, 0x1908, 0x1406, pixels.ctypes.data)
        error = gl("glGetError", ctypes.c_uint)()
        if error:
            raise RuntimeError(f"OpenGL error 0x{error:x}")
        gl("glBindFramebuffer", None, ctypes.c_uint, ctypes.c_uint)(0x8D40, 0)
        gl("glDeleteFramebuffers", None, ctypes.c_int, ctypes.POINTER(ctypes.c_uint))(1, ctypes.byref(framebuffer))
        gl("glDeleteTextures", None, ctypes.c_int, ctypes.POINTER(ctypes.c_uint))(1, ctypes.byref(target))
        return np.ascontiguousarray(pixels)


def clamp(value: float, low: float, high: float) -> float:
    return max(low, min(high, value))


def sample_bilinear(texture: np.ndarray, u: float, v: float) -> np.ndarray:
    height, width = texture.shape[:2]
    x = u * width - 0.5
    y = v * height - 0.5
    raw_x0 = math.floor(x)
    raw_y0 = math.floor(y)
    fx = x - raw_x0
    fy = y - raw_y0
    x0 = int(clamp(raw_x0, 0, width - 1))
    y0 = int(clamp(raw_y0, 0, height - 1))
    x1 = int(clamp(raw_x0 + 1, 0, width - 1))
    y1 = int(clamp(raw_y0 + 1, 0, height - 1))
    return ((1 - fx) * (1 - fy) * texture[y0, x0] + fx * (1 - fy) * texture[y0, x1] +
            (1 - fx) * fy * texture[y1, x0] + fx * fy * texture[y1, x1]).astype(np.float32)


def gather(texture: np.ndarray, u: float, v: float, component: int = 1) -> np.ndarray:
    height, width = texture.shape[:2]
    i0 = int(clamp(math.floor(u * width - 0.5), 0, width - 1))
    j0 = int(clamp(math.floor(v * height - 0.5), 0, height - 1))
    i1 = int(clamp(i0 + 1, 0, width - 1))
    j1 = int(clamp(j0 + 1, 0, height - 1))
    return np.array([texture[j1, i0, component], texture[j1, i1, component],
                     texture[j0, i1, component], texture[j0, i0, component]], dtype=np.float32)


def check_gather_rounding(gsr_source: str) -> dict:
    """Deterministic float32 gate for the (base + c)/width floor() discontinuity.

    Unlike the GPU pixel fixtures, this does not depend on rasterizer vUv interpolation.
    It proves the shader's gather-centering constant directly: with c=1.0, u*W-0.5 sits
    0.5 texel away from the floor() edge for every even width; with c=0.5 it lands exactly
    on the edge and float32 rounding pulls a column left for many widths.
    """
    import struct as _struct
    def _f32(x):
        return _struct.unpack("<f", _struct.pack("<f", x))[0]

    uses_centered = "(base + 1.0) / width" in gsr_source
    def bad_columns(width, c):
        bad = 0
        for base in range(1, width - 2):
            u = _f32((base + c) / width)
            if math.floor(_f32(u * _f32(float(width))) - 0.5) != base:
                bad += 1
        return bad

    widths = (2496, 2828, 2880, 5376)
    centered = {w: bad_columns(w, 1.0) for w in widths}
    legacy = {w: bad_columns(w, 0.5) for w in widths}
    legacy_bad_widths = sum(1 for W in range(4, 8193, 2) if
                            math.floor(_f32(_f32((W // 2 + 0.5) / W) * _f32(float(W))) - 0.5) == W // 2 - 1)
    passed = uses_centered and all(v == 0 for v in centered.values()) and legacy_bad_widths == 578
    return {"passed": passed, "name": "gather-rounding-float32-gate",
            "uses_centered_constant": uses_centered,
            "centered_bad_columns": centered, "legacy_bad_columns": legacy,
            "legacy_bad_even_widths_4_8192": legacy_bad_widths,
            "detail": "c=1.0 must give 0 shifted columns; c=0.5 must give 578 bad widths (A6 bug)"}


def f32(x: float) -> float:
    """Round to IEEE-754 binary32, matching the shader's highp float算术 and GL uniform upload."""
    return float(np.float32(x))


def gather_eye(texture: np.ndarray, uv: tuple[float, float], eye: int) -> np.ndarray:
    """Independent per-eye 2x2 gather reference.

    Deliberately works in INTEGER texel space: it never reconstructs a normalized u as
    (base + c) / width and feeds it back through floor(u*W - 0.5).  That float round-trip
    was the source of the pseudo-independent reference in A6 — it copied both the wrong
    gather column (g.z) and the floor() discontinuity bug from the shader, so GPU and CPU
    failed identically and mismatch stayed 0.  Here the four taps are indexed directly.
    """
    height, width = texture.shape[:2]
    # Mirror the shader's highp float evaluation so non-power-of-two widths land on
    # the same texels as the GPU (uViewport carries f32(1/width)).  The independence is
    # in indexing i0/i1 directly per eye, not in the float precision.
    inv_w, w_f = f32(1.0 / width), f32(float(width))
    lo = f32(eye * f32(0.5) * w_f)
    hi = f32(lo + f32(0.5) * w_f)
    footprint = f32(f32(uv[0] * w_f) - f32(0.5))
    i0 = int(clamp(math.floor(footprint), lo, max(lo, f32(hi - f32(2.0)))))
    i1 = int(clamp(i0 + 1, 0, width - 1))
    h_f = f32(float(height))
    j0 = int(clamp(math.floor(f32(f32(uv[1] * h_f) - f32(0.5))), 0, height - 1))
    j1 = int(clamp(j0 + 1, 0, height - 1))
    # textureGather order: .x=(i0,j0+1) .y=(i1,j0+1) .z=(i1,j0) .w=(i0,j0)
    result = np.array([texture[j1, i0, 1], texture[j1, i1, 1],
                       texture[j0, i1, 1], texture[j0, i0, 1]], dtype=np.float32)
    if footprint < lo:
        return np.array([result[0], result[0], result[3], result[3]], dtype=np.float32)
    if footprint >= hi - 1.0:
        return np.array([result[1], result[1], result[2], result[2]], dtype=np.float32)
    return result


def fast_lanczos2(x: float) -> float:
    w_a = x - 4.0
    w_b = x * w_a - w_a
    w_a *= w_a
    return w_b * w_a


def weight_y(dx: float, dy: float, c: float, std: float) -> np.ndarray:
    x = ((dx * dx) + (dy * dy)) * 0.55 + clamp(abs(c) * std, 0.0, 1.0)
    w = fast_lanczos2(x)
    return np.array([w, w * c], dtype=np.float32)


def reference_gsr(texture: np.ndarray) -> np.ndarray:
    height, width = texture.shape[:2]
    output = np.empty_like(texture)
    # uViewport.zw = f32(width/height), uViewport.xy = f32(1/width, 1/height).
    w_f, h_f = f32(float(width)), f32(float(height))
    inv_w, inv_h = f32(1.0 / width), f32(1.0 / height)
    for y in range(height):
        for x in range(width):
            v_uv = (f32((x + 0.5) * inv_w), f32((y + 0.5) * inv_h))
            color = sample_bilinear(texture, *v_uv).copy()
            img_x = f32(f32(v_uv[0] * w_f) - f32(0.5))
            img_y = f32(f32(v_uv[1] * h_f) + f32(0.5))
            pixel_x = math.floor(img_x)
            pixel_y = math.floor(img_y)
            coord = (f32(pixel_x * inv_w), f32(pixel_y * inv_h))
            pl = (f32(img_x - pixel_x), f32(img_y - pixel_y))
            eye = 1 if v_uv[0] >= 0.5 else 0
            left = gather_eye(texture, coord, eye)
            edge_vote = abs(left[2] - left[1]) + abs(color[1] - left[1]) + abs(color[1] - left[2])
            if edge_vote > 8.0 / 255.0:
                shifted = (f32(coord[0] + inv_w), coord[1])
                right = gather_eye(texture, (f32(shifted[0] + inv_w), shifted[1]), eye)
                up_down = np.empty(4, dtype=np.float32)
                up_down[:2] = gather_eye(texture, (shifted[0], f32(shifted[1] - inv_h)), eye)[[3, 2]]
                up_down[2:] = gather_eye(texture, (shifted[0], f32(shifted[1] + inv_h)), eye)[[1, 0]]
                mean = (left[1] + left[2] + right[0] + right[3]) * 0.25
                left = left - mean
                right = right - mean
                up_down = up_down - mean
                color_w = color[1] - mean
                total = float(np.abs(left).sum() + np.abs(right).sum() + np.abs(up_down).sum())
                std = 2.181818 / max(total, 1e-5)
                weights = np.zeros(2, dtype=np.float32)
                weights += weight_y(pl[0], pl[1] + 1.0, up_down[0], std)
                weights += weight_y(pl[0] - 1.0, pl[1] + 1.0, up_down[1], std)
                weights += weight_y(pl[0] - 1.0, pl[1] - 2.0, up_down[2], std)
                weights += weight_y(pl[0], pl[1] - 2.0, up_down[3], std)
                weights += weight_y(pl[0] + 1.0, pl[1] - 1.0, left[0], std)
                weights += weight_y(pl[0], pl[1] - 1.0, left[1], std)
                weights += weight_y(pl[0], pl[1], left[2], std)
                weights += weight_y(pl[0] + 1.0, pl[1], left[3], std)
                weights += weight_y(pl[0] - 1.0, pl[1] - 1.0, right[0], std)
                weights += weight_y(pl[0] - 2.0, pl[1] - 1.0, right[1], std)
                weights += weight_y(pl[0] - 2.0, pl[1], right[2], std)
                weights += weight_y(pl[0] - 1.0, pl[1], right[3], std)
                final_y = weights[1] / weights[0]
                max_y = max(max(left[1], left[2]), max(right[0], right[3]))
                min_y = min(min(left[1], left[2]), min(right[0], right[3]))
                final_y = clamp(2.0 * final_y, min_y, max_y)
                delta = clamp(final_y - color_w, -23.0 / 255.0, 23.0 / 255.0)
                color[:3] = np.clip(color[:3] + delta, 0.0, 1.0)
            output[y, x] = [color[0], color[1], color[2], 1.0]
    return output


def fovea_axis(u: float, a: float, F: float, s: float) -> float:
    e = u * s if u < a else (a * s + (u - a) if u < a + F else a * s + F + (u - a - F) * s)
    return e / (F + (1.0 - F) * s)


def foveate_uv(full_uv: tuple[float, float], eye: int, starts: tuple[float, float, float, float],
               layout: tuple[float, float, float]) -> tuple[float, float]:
    ax, ay = starts[0:2] if eye == 0 else starts[2:4]
    F, sx, sy = layout
    x = fovea_axis(full_uv[0] * 2.0 - eye, ax, F, sx)
    return ((x + eye) * 0.5, fovea_axis(full_uv[1], ay, F, sy))


def reference_blit_ext_gsr(texture: np.ndarray, crop: tuple[float, float, float, float],
                           out_width: int, out_height: int, foveated: bool = False,
                           starts: tuple[float, float, float, float] = (0.0, 0.0, 0.0, 0.0),
                           layout: tuple[float, float, float] = (0.45, 0.5, 0.5)) -> np.ndarray:
    """Reference for single-pass kBlitExtGsrFs: Y-flipped OES blit + eye crop isolation + 12-tap Lanczos2."""
    height, width = texture.shape[:2]
    inv_w, inv_h = 1.0 / width, 1.0 / height
    half_x = 0.5 / width
    output = np.empty((out_height, out_width, 4), dtype=np.float32)

    def luma(rgb: np.ndarray) -> float:
        return float(rgb[0]) * 0.2126 + float(rgb[1]) * 0.7152 + float(rgb[2]) * 0.0722

    def tap(ix: int, iy: int, i_min: int, i_max: int, j_min: int, j_max: int) -> float:
        tx = int(clamp(ix, i_min, i_max))
        ty = int(clamp(iy, j_min, j_max))
        return luma(texture[ty, tx, :3])

    for y in range(out_height):
        for x in range(out_width):
            v_uv = ((x + 0.5) / out_width, (y + 0.5) / out_height)
            full_uv = (v_uv[0], 1.0 - v_uv[1])
            eye = 1 if full_uv[0] >= 0.5 else 0
            uv = foveate_uv(full_uv, eye, starts, layout) if foveated else full_uv
            crop_min_x = crop[0] + eye * 0.5 * crop[2]
            crop_max_x = crop[0] + (eye * 0.5 + 0.5) * crop[2]
            eye_min = crop_min_x + eye * 1.5 * half_x
            eye_max = crop_max_x - (1.0 - eye) * 1.5 * half_x
            eye_mid = 0.5 * (crop_min_x + crop_max_x)
            eye_lo = (min(eye_min, eye_mid), crop[1])
            eye_hi = (max(eye_max, eye_mid), crop[1] + crop[3])
            sample_uv = (clamp(crop[0] + uv[0] * crop[2], eye_lo[0], eye_hi[0]),
                         clamp(crop[1] + uv[1] * crop[3], eye_lo[1], eye_hi[1]))
            col = sample_bilinear(texture, *sample_uv).copy()
            fovea_weight = 1.0
            f_lo, f_hi = eye_lo, eye_hi
            if foveated:
                ax, ay = starts[0:2] if eye == 0 else starts[2:4]
                F = layout[0]
                px_norm = full_uv[0] * 2.0 - eye
                py_norm = full_uv[1]
                d_in = min(px_norm - ax, (ax + F) - px_norm, py_norm - ay, (ay + F) - py_norm)
                t = clamp(d_in / 0.015, 0.0, 1.0)
                fovea_weight = t * t * (3.0 - 2.0 * t)
                e_lo = foveate_uv(((ax + eye) * 0.5, ay), eye, starts, layout)
                e_hi = foveate_uv(((ax + F + eye) * 0.5, ay + F), eye, starts, layout)
                f_lo = (clamp(crop[0] + e_lo[0] * crop[2], eye_lo[0], eye_hi[0]),
                        clamp(crop[1] + e_lo[1] * crop[3], eye_lo[1], eye_hi[1]))
                f_hi = (clamp(crop[0] + e_hi[0] * crop[2], eye_lo[0], eye_hi[0]),
                        clamp(crop[1] + e_hi[1] * crop[3], eye_lo[1], eye_hi[1]))
            if fovea_weight > 0.001:
                seam_x = crop[0] + 0.5 * crop[2]
                i_crop0 = max(0, math.floor(crop[0] * width + 0.01))
                i_crop1 = max(i_crop0, math.ceil((crop[0] + crop[2]) * width - 0.01) - 1)
                i_mid_left = int(clamp(math.floor(seam_x * width - 0.25), i_crop0, i_crop1))
                i_min = i_crop0 if eye == 0 else min(i_crop1, i_mid_left + 1)
                i_max = i_mid_left if eye == 0 else i_crop1
                j_min = max(0, math.floor(crop[1] * height + 0.01))
                j_max = max(j_min, math.ceil((crop[1] + crop[3]) * height - 0.01) - 1)
                if foveated:
                    i_min = max(i_min, math.floor(f_lo[0] * width + 0.01))
                    i_max = max(i_min, min(i_max, math.ceil(f_hi[0] * width - 0.01) - 1))
                    j_min = max(j_min, math.floor(f_lo[1] * height + 0.01))
                    j_max = max(j_min, min(j_max, math.ceil(f_hi[1] * height - 0.01) - 1))
                img_x = sample_uv[0] * width - 0.5
                img_y = sample_uv[1] * height + 0.5
                px = math.floor(img_x)
                py = math.floor(img_y)
                pl = (img_x - px, img_y - py)
                c = luma(col[:3])
                ly = tap(px, py, i_min, i_max, j_min, j_max)
                lz = tap(px, py - 1, i_min, i_max, j_min, j_max)
                edge_vote = abs(lz - ly) + abs(c - ly) + abs(c - lz)
                if edge_vote > 8.0 / 255.0:
                    lx = tap(px - 1, py, i_min, i_max, j_min, j_max)
                    lw = tap(px - 1, py - 1, i_min, i_max, j_min, j_max)
                    rx = tap(px + 1, py, i_min, i_max, j_min, j_max)
                    ry = tap(px + 2, py, i_min, i_max, j_min, j_max)
                    rz = tap(px + 2, py - 1, i_min, i_max, j_min, j_max)
                    rw = tap(px + 1, py - 1, i_min, i_max, j_min, j_max)
                    ux = tap(px, py - 2, i_min, i_max, j_min, j_max)
                    uy = tap(px + 1, py - 2, i_min, i_max, j_min, j_max)
                    uz = tap(px + 1, py + 1, i_min, i_max, j_min, j_max)
                    uw = tap(px, py + 1, i_min, i_max, j_min, j_max)
                    mean = (ly + lz + rx + rw) * 0.25
                    c -= mean
                    lx -= mean; ly -= mean; lz -= mean; lw -= mean
                    rx -= mean; ry -= mean; rz -= mean; rw -= mean
                    ux -= mean; uy -= mean; uz -= mean; uw -= mean
                    total = (abs(lx) + abs(ly) + abs(lz) + abs(lw) + abs(rx) + abs(ry) + abs(rz) +
                             abs(rw) + abs(ux) + abs(uy) + abs(uz) + abs(uw))
                    std = 2.181818 / max(total, 1e-5)
                    weights = np.zeros(2, dtype=np.float32)
                    weights += weight_y(pl[0], pl[1] + 1.0, ux, std)
                    weights += weight_y(pl[0] - 1.0, pl[1] + 1.0, uy, std)
                    weights += weight_y(pl[0] - 1.0, pl[1] - 2.0, uz, std)
                    weights += weight_y(pl[0], pl[1] - 2.0, uw, std)
                    weights += weight_y(pl[0] + 1.0, pl[1] - 1.0, lx, std)
                    weights += weight_y(pl[0], pl[1] - 1.0, ly, std)
                    weights += weight_y(pl[0], pl[1], lz, std)
                    weights += weight_y(pl[0] + 1.0, pl[1], lw, std)
                    weights += weight_y(pl[0] - 1.0, pl[1] - 1.0, rx, std)
                    weights += weight_y(pl[0] - 2.0, pl[1] - 1.0, ry, std)
                    weights += weight_y(pl[0] - 2.0, pl[1], rz, std)
                    weights += weight_y(pl[0] - 1.0, pl[1], rw, std)
                    final_y = weights[1] / weights[0]
                    max_y = max(ly, lz, rx, rw)
                    min_y = min(ly, lz, rx, rw)
                    final_y = clamp(2.0 * final_y, min_y, max_y)
                    delta = clamp(final_y - c, -23.0 / 255.0, 23.0 / 255.0) * fovea_weight
                    col[:3] = np.clip(col[:3] + delta, 0.0, 1.0)
            output[y, x] = [col[0], col[1], col[2], 1.0]
    return output


def encode_motion_rg8(motion: np.ndarray) -> np.ndarray:
    encoded = motion.copy()
    encoded[:, :, :2] = np.clip((motion[:, :, :2] * 127.0 + 128.0) / 255.0, 0.0, 1.0)
    return encoded


def encode_motion_rg8_u8(motion_int8: np.ndarray) -> np.ndarray:
    clamped = np.clip(np.asarray(motion_int8, dtype=np.int32), -127, 127)
    return np.ascontiguousarray(clamped + 128, dtype=np.uint8)


def decode_motion_rg8_u8(encoded_u8: np.ndarray) -> np.ndarray:
    raw = encoded_u8.astype(np.float32) / 255.0
    decoded = np.zeros((encoded_u8.shape[0], encoded_u8.shape[1], 4), dtype=np.float32)
    decoded[:, :, :2] = (raw[:, :, :2] * 255.0 - 128.0) / 127.0
    decoded[:, :, 3] = 1.0
    return decoded


def smoothstep(edge0: float, edge1: float, x: float) -> float:
    t = clamp((x - edge0) / (edge1 - edge0), 0.0, 1.0)
    return t * t * (3.0 - 2.0 * t)


def sample_motion_delta(motion: np.ndarray, raw_motion_uv: tuple[float, float], eye: int,
                        scale: tuple[float, float] = (1.0, 1.0)) -> tuple[float, float]:
    mh, mw = motion.shape[:2]
    m_half_x = 0.5 / mw
    m_half_y = 0.5 / mh
    m_step_x = 2.0 * m_half_x
    m_step_y = 2.0 * m_half_y
    m_lo_x = eye * 0.5 + m_half_x
    m_hi_x = 0.5 + eye * 0.5 - m_half_x
    m_lo_y = m_half_y
    m_hi_y = 1.0 - m_half_y
    mu = (clamp(raw_motion_uv[0], m_lo_x, m_hi_x), clamp(raw_motion_uv[1], m_lo_y, m_hi_y))
    m = sample_bilinear(motion, *mu)[:2]
    m_l = sample_bilinear(motion, clamp(mu[0] - m_step_x, m_lo_x, m_hi_x), mu[1])[:2]
    m_r = sample_bilinear(motion, clamp(mu[0] + m_step_x, m_lo_x, m_hi_x), mu[1])[:2]
    m_u = sample_bilinear(motion, mu[0], clamp(mu[1] - m_step_y, m_lo_y, m_hi_y))[:2]
    m_d = sample_bilinear(motion, mu[0], clamp(mu[1] + m_step_y, m_lo_y, m_hi_y))[:2]
    jump = max(
        math.hypot(float(m_r[0] - m[0]), float(m_r[1] - m[1])),
        math.hypot(float(m_l[0] - m[0]), float(m_l[1] - m[1])),
        math.hypot(float(m_d[0] - m[0]), float(m_d[1] - m[1])),
        math.hypot(float(m_u[0] - m[0]), float(m_u[1] - m[1])),
    )
    damp = 1.0 - smoothstep(0.016, 0.040, jump)
    dx = float(m[0]) * damp * scale[0]
    dy = float(m[1]) * damp * scale[1]
    # Isotropic per-eye clamp (P3-2 A1): dx lives on a half-width eye, so double it before
    # the magnitude check to give vertical motion the same 5%-of-eye reach as horizontal.
    eye_dx = dx * 2.0
    d_len = math.hypot(eye_dx, dy)
    if d_len > 0.05:
        k = 0.05 / d_len
        dx *= k
        dy *= k
    return (dx, dy)


def reference_external(texture: np.ndarray, crop: tuple[float, float, float, float],
                       out_width: int, out_height: int, motion: np.ndarray,
                       field_scale: tuple[float, float] = (1.0, 1.0),
                       scale: tuple[float, float] = (1.0, 1.0)) -> np.ndarray:
    height, width = texture.shape[:2]
    half_x = 0.5 / width
    output = np.empty((out_height, out_width, 4), dtype=np.float32)
    for y in range(out_height):
        for x in range(out_width):
            v_uv = ((x + 0.5) / out_width, (y + 0.5) / out_height)
            uv = (v_uv[0], 1.0 - v_uv[1])
            eye = 1 if v_uv[0] >= 0.5 else 0
            raw_mx = eye * 0.5 + (uv[0] - eye * 0.5) * field_scale[0]
            raw_my = uv[1] * field_scale[1]
            dx, dy = sample_motion_delta(motion, (raw_mx, raw_my), eye, scale)
            uv = (uv[0] - dx, uv[1] - dy)
            uv = (clamp(uv[0], eye * 0.5, 0.5 + eye * 0.5), clamp(uv[1], 0.0, 1.0))
            sample = (crop[0] + uv[0] * crop[2], crop[1] + uv[1] * crop[3])
            crop_min = crop[0] + eye * 0.5 * crop[2]
            crop_max = crop_min + 0.5 * crop[2]
            eye_min = crop_min + eye * 1.5 * half_x
            eye_max = crop_max - (1.0 - eye) * 1.5 * half_x
            eye_mid = 0.5 * (crop_min + crop_max)
            y_min = crop[1] + 0.5 / height
            y_max = crop[1] + crop[3] - 0.5 / height
            y_mid = crop[1] + 0.5 * crop[3]
            sample = (clamp(sample[0], min(eye_min, eye_mid), max(eye_max, eye_mid)),
                      clamp(sample[1], min(y_min, y_mid), max(y_max, y_mid)))
            output[y, x] = [*sample_bilinear(texture, *sample)[:3], 1.0]
    return output


def reference_kept_moved(texture: np.ndarray, out_width: int, out_height: int,
                         motion: np.ndarray,
                         field_scale: tuple[float, float] = (1.0, 1.0),
                         scale: tuple[float, float] = (1.0, 1.0)) -> np.ndarray:
    height, width = texture.shape[:2]
    half_x = 0.5 / width
    half_y = 0.5 / height
    output = np.empty((out_height, out_width, 4), dtype=np.float32)
    for y in range(out_height):
        for x in range(out_width):
            v_uv = ((x + 0.5) / out_width, (y + 0.5) / out_height)
            uv = (v_uv[0], 1.0 - v_uv[1])
            eye = 1 if v_uv[0] >= 0.5 else 0
            raw_mx = eye * 0.5 + (uv[0] - eye * 0.5) * field_scale[0]
            raw_my = uv[1] * field_scale[1]
            dx, dy = sample_motion_delta(motion, (raw_mx, raw_my), eye, scale)
            uv = (uv[0] - dx, uv[1] - dy)
            uv = (clamp(uv[0], eye * 0.5 + half_x, 0.5 + eye * 0.5 - half_x),
                  clamp(uv[1], half_y, 1.0 - half_y))
            output[y, x] = [*sample_bilinear(texture, uv[0], 1.0 - uv[1])[:3], 1.0]
    return output


def gsr_texture(gradient: bool, width: int = 16) -> np.ndarray:
    """Left-red/right-blue fixture.  width is the ACTUAL buffer width and must be even.

    Non-power-of-two widths (52, 2880, ...) exercise the float32 floor() discontinuity
    that (base+0.5)/width used to land on; power-of-two 16 masks it.
    """
    half = width // 2
    texture = np.zeros((8, width, 4), dtype=np.float32)
    if gradient:
        rng = np.random.default_rng(0xA5)
        texture[:, :, :3] = rng.random((8, width, 3), dtype=np.float32)
        texture[:, :half, 0] = rng.uniform(0.75, 1.0, (8, half))
        texture[:, :half, 2] = rng.uniform(0.0, 0.25, (8, half))
        texture[:, half:, 0] = rng.uniform(0.0, 0.25, (8, half))
        texture[:, half:, 2] = rng.uniform(0.75, 1.0, (8, half))
        texture[:, :, 3] = 1.0
        return texture
    for x in range(width):
        color = (1.0, 0.0, 0.0, 1.0) if x < half else (0.0, 0.0, 1.0, 1.0)
        texture[:, x] = color
    return texture


def external_texture(gradient: bool) -> tuple[np.ndarray, tuple[float, float, float, float]]:
    width, height = 2880, 16
    crop = (16.0 / width, 1.0 / height, 2828.0 / width, 14.0 / height)
    texture = np.zeros((height, width, 4), dtype=np.float32)
    texture[:] = (0.0, 1.0, 0.0, 1.0)
    seam = 1430.0
    for x in range(16, 2844):
        if x < int(seam):
            color = (1.0, x / width, 0.0, 1.0) if gradient else (1.0, 0.0, 0.0, 1.0)
        else:
            color = ((x - seam) / (width - seam), 0.0, 1.0, 1.0) if gradient else (0.0, 0.0, 1.0, 1.0)
        texture[:, x] = color
    return texture, crop


def external_single_sided_texture() -> tuple[np.ndarray, tuple[float, float, float, float]]:
    """Real MediaCodec/V4L2 layout: 2828-wide visible frame in a 2880-wide buffer.

    Padding is on the RIGHT only (left=0, right=2828).  The decoder applies its
    half-texel inset only beside padding (video_decoder.cpp:558-561), so the published
    crop is (0, 0, 2827.5/2880, 1).  That makes the true eye seam sit at texel 1414.0,
    while crop.x + 0.5*crop.z = 1413.75 — a 0.25-texel offset toward the left eye.
    A one-sided inset of only 1.0*uHalfTexel then samples 25% of the left eye into the
    right eye's seam column.
    """
    width, height = 2880, 16
    left, right = 0, 2828
    texture = np.zeros((height, width, 4), dtype=np.float32)
    texture[:] = (0.0, 0.0, 0.0, 1.0)  # right-side padding: black
    for x in range(left, right):
        color = (1.0, 0.0, 0.0, 1.0) if x < right // 2 else (0.0, 0.0, 1.0, 1.0)
        texture[:, x] = color
    x0 = (left + (0.5 if left > 0 else 0.0)) / width
    x1 = (right - (0.5 if right < width else 0.0)) / width
    crop = (x0, 0.0, x1 - x0, 1.0)
    return texture, crop


def external_seam_motion() -> np.ndarray:
    motion = np.zeros((2, 2, 4), dtype=np.float32)
    motion[:, :, 0] = (-0.02, 0.02)
    motion[:, :, 3] = 1.0
    return motion


def kept_texture(gradient: bool, width: int = 512, height: int = 16) -> np.ndarray:
    half = width // 2
    texture = np.zeros((height, width, 4), dtype=np.float32)
    if not gradient:
        texture[:, :half] = (1.0, 0.0, 0.0, 1.0)
        texture[:, half:] = (0.0, 0.0, 1.0, 1.0)
        return texture
    for x in range(width):
        eye_x = (x if x < half else x - half) / float(half)
        # 4-cycle piecewise-linear triangle wave inside each eye so small right-eye UV shifts
        # produce large, unambiguous pixel deltas while keeping bilinear interpolation exact.
        phase = (eye_x * 4.0) % 1.0
        wave = 2.0 * phase if phase < 0.5 else 2.0 * (1.0 - phase)
        if x < half:
            texture[:, x] = (1.0, wave, 0.0, 1.0)
        else:
            texture[:, x] = (0.0, wave, 1.0, 1.0)
    return texture


def varying_per_eye_motion(width: int = 16, height: int = 4) -> np.ndarray:
    half = width // 2
    motion = np.zeros((height, width, 4), dtype=np.float32)
    for x in range(half):
        t = x / max(1, half - 1)
        # Step per cell <= 0.0057 < 0.008 so edge-jump damping stays 1.0 inside each eye.
        motion[:, x, 0] = -0.020 + 0.035 * t
        motion[:, half + x, 0] = -0.020 + 0.040 * t
    motion[:, :, 3] = 1.0
    return motion


def asymmetric_2d_texture(width: int = 512, height: int = 64) -> np.ndarray:
    """Per-eye 2D gradient texture (X + Y) keeping left B == 0 and right R == 0 for solid_eyes isolation."""
    half = width // 2
    texture = np.zeros((height, width, 4), dtype=np.float32)
    gx = np.linspace(0.0, 1.0, half, dtype=np.float32)
    for y in range(height):
        gy = y / float(max(1, height - 1))
        texture[y, :half, 0] = gx
        texture[y, :half, 1] = gy
        texture[y, :half, 3] = 1.0
        texture[y, half:, 1] = 1.0 - gy
        texture[y, half:, 2] = gx
        texture[y, half:, 3] = 1.0
    return texture


def asymmetric_clamp_motion(width: int = 16, height: int = 4) -> np.ndarray:
    """Left eye: pure vertical dy=+0.045 (eye-len 0.045 <= 0.05, rejects legacy 0.025 cap).
    Right eye: diagonal (dx=+0.025, dy=-0.040) -> eye-len 0.0640 > 0.05 while raw len 0.0472 <= 0.05,
    rejecting both legacy 0.025 cap and forgetting delta.x * 2.0 (or removing the clamp).
    """
    half = width // 2
    motion = np.zeros((height, width, 4), dtype=np.float32)
    motion[:, :half, 0] = 0.0
    motion[:, :half, 1] = 0.045
    motion[:, half:, 0] = 0.025
    motion[:, half:, 1] = -0.040
    motion[:, :, 3] = 1.0
    return motion


def horizontal_clamp_motion(width: int = 16, height: int = 4) -> np.ndarray:
    """Pure horizontal dx=+-0.040: eye-len 0.080 > 0.05 clamps to +-0.025 (5% eye width);
    forgetting delta.x * 2.0 leaves dx=+-0.040 unclamped (0.030 eye-X error).
    """
    half = width // 2
    motion = np.zeros((height, width, 4), dtype=np.float32)
    motion[:, :half, 0] = 0.040
    motion[:, half:, 0] = -0.040
    motion[:, :, 3] = 1.0
    return motion


def external_vertical_pad_texture() -> tuple[np.ndarray, tuple[float, float, float, float]]:
    """Visible rows [2, 30) in a 32-row buffer; top/bottom padding rows [0,2) and [30,32) are bright green.

    With uSharpen=0 and vertical motion pushing uv.y to 0/1, missing the half-texel yMin/yMax
    clamp blends 50% green padding into the visible top/bottom rows.
    """
    width, height = 512, 32
    texture = np.zeros((height, width, 4), dtype=np.float32)
    texture[:] = (0.0, 1.0, 0.0, 1.0)
    half = width // 2
    texture[2:30, :half] = (1.0, 0.0, 0.0, 1.0)
    texture[2:30, half:] = (0.0, 0.0, 1.0, 1.0)
    crop = (0.0, 2.0 / height, 1.0, 28.0 / height)
    return texture, crop


def compare(name: str, actual: np.ndarray, expected: np.ndarray, tolerance: float,
            solid_eyes: bool, out_dir: Path) -> dict:
    finite = bool(np.isfinite(actual).all())
    difference = np.abs(actual - expected)
    max_error = float(difference.max())
    mismatch = difference > tolerance
    mismatch_count = int(mismatch.any(axis=2).sum())
    isolation_errors = 0
    if solid_eyes:
        height, width = actual.shape[:2]
        left = actual[:, : width // 2]
        right = actual[:, width // 2 :]
        isolation_errors = int((left[:, :, 2] > tolerance).sum() + (right[:, :, 0] > tolerance).sum())
    passed = finite and mismatch_count == 0 and isolation_errors == 0
    image = np.rint(np.clip(actual[:, :, :3], 0.0, 1.0) * 255.0).astype(np.uint8)
    write_png(out_dir / f"{name}.png", image)
    first = None
    if mismatch_count:
        y, x = np.argwhere(mismatch.any(axis=2))[0]
        first = {"x": int(x), "y": int(y), "actual": actual[y, x].tolist(),
                 "expected": expected[y, x].tolist()}
    return {"name": name, "passed": passed, "finite": finite, "tolerance": tolerance,
            "mismatch_pixels": mismatch_count, "max_abs_error": max_error,
            "isolation_errors": isolation_errors, "first_mismatch": first,
            "image": str((out_dir / f"{name}.png").relative_to(ROOT))}


def write_png(path: Path, rgb: np.ndarray) -> None:
    height, width = rgb.shape[:2]
    raw = b"".join(b"\x00" + rgb[y].tobytes() for y in range(height))
    def chunk(kind: bytes, data: bytes) -> bytes:
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data) & 0xFFFFFFFF)
    png = (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)) +
           chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))
    path.write_bytes(png)


def selftest_mutations(out_dir: Path, label: str) -> int:
    """Re-run the pipeline once per mutation and require every one to be rejected.

    A mutation counts as caught only when the child run exits non-zero AND wrote a
    report with status FAILED (a crash before the report is written is not a catch).
    """
    out_root = out_dir / "selftest"
    missed = []
    for mutation in MUTATIONS:
        if mutation in SELFTEST_NOT_ASSERTED:
            print(f"NOTE mutation {mutation} not asserted: {SELFTEST_NOT_ASSERTED[mutation]}")
            continue
        sub_label = f"{label}-mut-{mutation}"
        cmd = [sys.executable, str(Path(__file__).resolve()), "--mutate", mutation,
               "--label", sub_label, "--out", str(out_root)]
        try:
            proc = subprocess.run(cmd, capture_output=True, text=True, timeout=600)
        except Exception as error:  # noqa: BLE001 - any failure to run is a test failure
            print(f"FAIL mutation {mutation} could not run: {type(error).__name__}: {error}")
            missed.append(mutation)
            continue
        report_path = out_root / f"{sub_label}.json"
        caught = False
        if proc.returncode != 0 and report_path.exists():
            try:
                report = json.loads(report_path.read_text(encoding="utf-8"))
                caught = report.get("status") == "FAILED" and report.get("mutations") == [mutation]
            except Exception:  # noqa: BLE001
                caught = False
        if caught:
            print(f"PASS mutation {mutation} rejected (exit {proc.returncode})")
        else:
            print(f"FAIL mutation {mutation} NOT rejected (exit {proc.returncode})")
            missed.append(mutation)
    if missed:
        print(f"FAIL: shader mutation selftest: {len(missed)}/{len(MUTATIONS)} mutations not rejected: "
              f"{', '.join(missed)}")
        return 1
    asserted = len(MUTATIONS) - len(SELFTEST_NOT_ASSERTED)
    print(f"PASS: shader mutation selftest: {asserted}/{asserted} asserted historical regressions rejected "
          f"({len(SELFTEST_NOT_ASSERTED)} known-not-asserted)")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--mutate", action="append", default=[], choices=MUTATIONS)
    parser.add_argument("--selftest", action="store_true",
                        help="after the baseline passes, run every --mutate variant and require rejection")
    parser.add_argument("--label", default="current")
    parser.add_argument("--out", type=Path, default=ROOT / "build/evidence/shader-pixels")
    args = parser.parse_args()
    out_dir = args.out.resolve()
    out_dir.mkdir(parents=True, exist_ok=True)
    vertex_raw, foveate_raw, gsr_raw, blit_ext_gsr_raw, external_raw, blit_ext_raw, kept_moved_raw = extract_shaders()
    gsr_raw, external_raw, kept_moved_raw = apply_mutations(gsr_raw, external_raw, kept_moved_raw, args.mutate)
    vertex = desktop_vertex(vertex_raw)
    gsr_fragment = desktop_fragment(gsr_raw, False)
    blit_ext_gsr_fragment = desktop_fragment(blit_ext_gsr_raw, True)
    external_fragment = desktop_fragment(foveate_raw + external_raw, True)
    blit_ext_fragment = desktop_fragment(foveate_raw + blit_ext_raw, True)
    kept_moved_fragment = desktop_fragment(kept_moved_raw, False)
    context = WglContext()
    runner = GlRunner(context)
    results = []
    try:
        gsr_program = runner.compile(vertex, gsr_fragment)
        blit_ext_gsr_program = runner.compile(vertex, blit_ext_gsr_fragment)
        external_program = runner.compile(vertex, external_fragment)
        blit_ext_program = runner.compile(vertex, blit_ext_fragment)
        kept_moved_program = runner.compile(vertex, kept_moved_fragment)
        runner.set4f(gsr_program, "uRect", (0.0, 0.0, 1.0, 1.0))
        runner.set1f(gsr_program, "uSharpen", 0.5)
        runner.set1f(gsr_program, "uVibrance", 0.0)
        runner.set1f(gsr_program, "uDarkGamma", 0.0)
        # w16 (power of two) is the pixel-exact fixture: uViewport=1/16 is exact, so the
        # double/float coordinate chains agree and it cleanly distinguishes g.w from g.z.
        # Non-power-of-two widths are covered by solid fixtures (cross-eye isolation) and
        # by the deterministic float32 rounding gate below; their gradient fixtures are
        # excluded because rasterizer vUv interpolation is driver-specific, not a contract.
        for width, gradient in ((16, False), (16, True), (52, False), (2880, False)):
            texture = gsr_texture(gradient, width)
            suffix = "gradient" if gradient else "solid"
            name = f"{args.label}-gsr-w{width}-{suffix}"
            gpu_texture = runner.texture(texture.shape[1], texture.shape[0], texture)
            runner.set4f(gsr_program, "uViewport", (1.0 / texture.shape[1], 1.0 / texture.shape[0],
                                                    float(texture.shape[1]), float(texture.shape[0])))
            runner.set1i(gsr_program, "uTex", 0)
            actual = runner.render(gsr_program, texture.shape[1], texture.shape[0], [(0, gpu_texture)])
            expected = reference_gsr(texture)
            results.append(compare(name, actual, expected, 0.01, not gradient, out_dir))
        rounding_result = check_gather_rounding(gsr_raw)
        results.append(rounding_result)
        motion = np.zeros((2, 2, 4), dtype=np.float32)
        motion_texture = runner.texture(2, 2, encode_motion_rg8(motion))
        runner.set4f(external_program, "uRect", (0.0, 0.0, 1.0, 1.0))
        runner.set1i(external_program, "uFoveated", 0)
        runner.set1i(external_program, "uTex", 0)
        runner.set1i(external_program, "uMotion", 1)
        runner.set2f(external_program, "uScale", 1.0, 1.0)
        runner.set2f(external_program, "uField", 1.0, 1.0)
        runner.set2f(external_program, "uMotionHalfTexel", 0.25, 0.25)
        for gradient in (False, True):
            texture, crop = external_texture(gradient)
            name = f"{args.label}-external-{'gradient' if gradient else 'solid'}"
            gpu_texture = runner.texture(texture.shape[1], texture.shape[0], texture)
            runner.set4f(external_program, "uCrop", crop)
            runner.set2f(external_program, "uHalfTexel", 0.5 / texture.shape[1], 0.5 / texture.shape[0])
            actual = runner.render(external_program, 512, 8, [(0, gpu_texture), (1, motion_texture)])
            expected = reference_external(texture, crop, 512, 8, motion)
            results.append(compare(name, actual, expected, 0.005, not gradient, out_dir))
        texture, crop = external_texture(False)
        motion = external_seam_motion()
        motion_texture = runner.texture(2, 2, encode_motion_rg8(motion))
        gpu_texture = runner.texture(texture.shape[1], texture.shape[0], texture)
        runner.set4f(external_program, "uCrop", crop)
        runner.set2f(external_program, "uHalfTexel", 0.5 / texture.shape[1], 0.5 / texture.shape[0])
        name = f"{args.label}-external-motion-seam"
        actual = runner.render(external_program, 512, 8, [(0, gpu_texture), (1, motion_texture)])
        expected = reference_external(texture, crop, 512, 8, motion)
        results.append(compare(name, actual, expected, 0.005, True, out_dir))

        # Real one-sided decoder padding: 2828 visible in a 2880 buffer, right pad only.
        # A 1.0 half-texel inner seam mixes 25% of the left eye into the right seam; the
        # 1.5 half-texel fix removes it.  Isolation check catches cross-eye bleed.
        texture, crop = external_single_sided_texture()
        motion = external_seam_motion()
        motion_texture = runner.texture(2, 2, encode_motion_rg8(motion))
        gpu_texture = runner.texture(texture.shape[1], texture.shape[0], texture)
        runner.set4f(external_program, "uCrop", crop)
        runner.set2f(external_program, "uHalfTexel", 0.5 / texture.shape[1], 0.5 / texture.shape[0])
        name = f"{args.label}-external-one-sided-pad"
        actual = runner.render(external_program, 512, 8, [(0, gpu_texture), (1, motion_texture)])
        expected = reference_external(texture, crop, 512, 8, motion)
        results.append(compare(name, actual, expected, 0.005, True, out_dir))

        # uField < 1.0 fixtures for kExternalMovedFs (PICO 4 5120/5376 + 0.85/0.90):
        # verify both cross-eye isolation and right-eye per-eye motionUv = 0.5 + (uv.x - 0.5) * uField.x.
        ufield_cases = (
            ("pico4", (5120.0 / 5376.0, 2560.0 / 2688.0)),
            ("085x090", (0.85, 0.90)),
        )
        grad_kept = kept_texture(True, 512, 16)
        solid_kept = kept_texture(False, 512, 16)
        gpu_grad_ext = runner.texture(grad_kept.shape[1], grad_kept.shape[0], grad_kept)
        gpu_solid_ext = runner.texture(solid_kept.shape[1], solid_kept.shape[0], solid_kept)
        var_motion = varying_per_eye_motion(16, 4)
        gpu_var_motion = runner.texture(var_motion.shape[1], var_motion.shape[0], encode_motion_rg8(var_motion))
        seam_motion = external_seam_motion()
        gpu_seam_motion = runner.texture(seam_motion.shape[1], seam_motion.shape[0], encode_motion_rg8(seam_motion))
        full_crop = (0.0, 0.0, 1.0, 1.0)
        runner.set4f(external_program, "uCrop", full_crop)
        runner.set2f(external_program, "uHalfTexel", 0.5 / grad_kept.shape[1], 0.5 / grad_kept.shape[0])
        runner.set2f(external_program, "uScale", 1.0, 1.0)
        for tag, fscale in ufield_cases:
            runner.set2f(external_program, "uField", fscale[0], fscale[1])
            runner.set2f(external_program, "uMotionHalfTexel", 0.5 / seam_motion.shape[1], 0.5 / seam_motion.shape[0])
            actual = runner.render(external_program, 512, 8, [(0, gpu_solid_ext), (1, gpu_seam_motion)])
            expected = reference_external(solid_kept, full_crop, 512, 8, seam_motion, fscale)
            results.append(compare(f"{args.label}-external-ufield-{tag}-solid", actual, expected, 0.005, True, out_dir))
            runner.set2f(external_program, "uMotionHalfTexel", 0.5 / var_motion.shape[1], 0.5 / var_motion.shape[0])
            actual = runner.render(external_program, 512, 8, [(0, gpu_grad_ext), (1, gpu_var_motion)])
            expected = reference_external(grad_kept, full_crop, 512, 8, var_motion, fscale)
            results.append(compare(f"{args.label}-external-ufield-{tag}-gradient", actual, expected, 0.005, False, out_dir))

        # kKeptMovedFs: WGL compile + pixel render (uField=1.0, uField<1.0, and cross-eye isolation)
        runner.set4f(kept_moved_program, "uRect", (0.0, 0.0, 1.0, 1.0))
        runner.set1i(kept_moved_program, "uFoveated", 0)
        runner.set1i(kept_moved_program, "uTex", 0)
        runner.set1i(kept_moved_program, "uMotion", 1)
        runner.set1f(kept_moved_program, "uSharpen", 0.0)
        runner.set1f(kept_moved_program, "uVibrance", 0.0)
        runner.set1f(kept_moved_program, "uDarkGamma", 0.0)
        runner.set2f(kept_moved_program, "uInvTexSize", 1.0 / grad_kept.shape[1], 1.0 / grad_kept.shape[0])
        runner.set2f(kept_moved_program, "uHalfTexel", 0.5 / grad_kept.shape[1], 0.5 / grad_kept.shape[0])
        runner.set2f(kept_moved_program, "uScale", 1.0, 1.0)
        for tag, fscale in (("100", (1.0, 1.0)), *ufield_cases):
            runner.set2f(kept_moved_program, "uField", fscale[0], fscale[1])
            runner.set2f(kept_moved_program, "uMotionHalfTexel", 0.5 / seam_motion.shape[1], 0.5 / seam_motion.shape[0])
            actual = runner.render(kept_moved_program, 512, 8, [(0, gpu_solid_ext), (1, gpu_seam_motion)])
            expected = reference_kept_moved(solid_kept, 512, 8, seam_motion, fscale)
            results.append(compare(f"{args.label}-kept-moved-ufield-{tag}-solid", actual, expected, 0.005, True, out_dir))
            runner.set2f(kept_moved_program, "uMotionHalfTexel", 0.5 / var_motion.shape[1], 0.5 / var_motion.shape[0])
            actual = runner.render(kept_moved_program, 512, 8, [(0, gpu_grad_ext), (1, gpu_var_motion)])
            expected = reference_kept_moved(grad_kept, 512, 8, var_motion, fscale)
            results.append(compare(f"{args.label}-kept-moved-ufield-{tag}-gradient", actual, expected, 0.005, False, out_dir))

        # Explicit signed GL_RG8 (GL_UNSIGNED_BYTE) round-trip proof on both kKeptMovedFs and kExternalMovedFs:
        # verifies exact zero at byte 128 (128/255), symmetric negative/positive shift, and no sign-flip/overflow.
        rg8_scale = (0.02, 0.02)
        runner.set2f(kept_moved_program, "uField", 1.0, 1.0)
        runner.set2f(kept_moved_program, "uMotionHalfTexel", 0.25, 0.25)
        runner.set2f(kept_moved_program, "uScale", rg8_scale[0], rg8_scale[1])
        runner.set2f(external_program, "uField", 1.0, 1.0)
        runner.set2f(external_program, "uMotionHalfTexel", 0.25, 0.25)
        runner.set2f(external_program, "uScale", rg8_scale[0], rg8_scale[1])
        runner.set4f(external_program, "uCrop", full_crop)
        for tag, vx in (("neg127", -127), ("neg10", -10), ("zero", 0), ("pos10", 10), ("pos127", 127)):
            raw_i8 = np.zeros((2, 2, 2), dtype=np.int32)
            raw_i8[:, :, 0] = vx
            rg8_bytes = encode_motion_rg8_u8(raw_i8)
            gpu_rg8 = runner.texture_rg8(2, 2, rg8_bytes)
            decoded_m = decode_motion_rg8_u8(rg8_bytes)
            tol = 1e-4 if vx == 0 else 0.005
            actual_kept = runner.render(kept_moved_program, 256, 8, [(0, gpu_grad_ext), (1, gpu_rg8)])
            expected_kept = reference_kept_moved(grad_kept, 256, 8, decoded_m, (1.0, 1.0), rg8_scale)
            results.append(compare(f"{args.label}-kept-rg8-{tag}", actual_kept, expected_kept, tol, False, out_dir))
            actual_ext = runner.render(external_program, 256, 8, [(0, gpu_grad_ext), (1, gpu_rg8)])
            expected_ext = reference_external(grad_kept, full_crop, 256, 8, decoded_m, (1.0, 1.0), rg8_scale)
            results.append(compare(f"{args.label}-external-rg8-{tag}", actual_ext, expected_ext, tol, False, out_dir))

        # P3-2 A1: isotropic per-eye clamp proof (vertical + over-cap diagonal + pure horizontal)
        # and non-zero vertical padding proof on kExternalMovedFs with uSharpen=0.
        tex_2d = asymmetric_2d_texture(512, 64)
        gpu_tex_2d = runner.texture(tex_2d.shape[1], tex_2d.shape[0], tex_2d)
        aniso_motion = asymmetric_clamp_motion(16, 4)
        gpu_aniso_motion = runner.texture(aniso_motion.shape[1], aniso_motion.shape[0],
                                          encode_motion_rg8(aniso_motion))
        horiz_motion = horizontal_clamp_motion(16, 4)
        gpu_horiz_motion = runner.texture(horiz_motion.shape[1], horiz_motion.shape[0],
                                          encode_motion_rg8(horiz_motion))
        runner.set2f(kept_moved_program, "uField", 1.0, 1.0)
        runner.set2f(kept_moved_program, "uScale", 1.0, 1.0)
        runner.set2f(kept_moved_program, "uHalfTexel", 0.5 / tex_2d.shape[1], 0.5 / tex_2d.shape[0])
        runner.set2f(kept_moved_program, "uInvTexSize", 1.0 / tex_2d.shape[1], 1.0 / tex_2d.shape[0])
        runner.set2f(kept_moved_program, "uMotionHalfTexel",
                     0.5 / aniso_motion.shape[1], 0.5 / aniso_motion.shape[0])
        for mtag, mfield, gpu_m in (("isotropic-clamp", aniso_motion, gpu_aniso_motion),
                                    ("horizontal-clamp", horiz_motion, gpu_horiz_motion)):
            actual_kept_a1 = runner.render(kept_moved_program, 512, 64, [(0, gpu_tex_2d), (1, gpu_m)])
            expected_kept_a1 = reference_kept_moved(tex_2d, 512, 64, mfield, (1.0, 1.0), (1.0, 1.0))
            results.append(compare(f"{args.label}-kept-moved-{mtag}",
                                   actual_kept_a1, expected_kept_a1, 0.005, True, out_dir))

        runner.set1f(external_program, "uSharpen", 0.0)
        runner.set4f(external_program, "uCrop", full_crop)
        runner.set2f(external_program, "uField", 1.0, 1.0)
        runner.set2f(external_program, "uScale", 1.0, 1.0)
        runner.set2f(external_program, "uHalfTexel", 0.5 / tex_2d.shape[1], 0.5 / tex_2d.shape[0])
        runner.set2f(external_program, "uMotionHalfTexel",
                     0.5 / aniso_motion.shape[1], 0.5 / aniso_motion.shape[0])
        for mtag, mfield, gpu_m in (("isotropic-clamp", aniso_motion, gpu_aniso_motion),
                                    ("horizontal-clamp", horiz_motion, gpu_horiz_motion)):
            actual_ext_a1 = runner.render(external_program, 512, 64, [(0, gpu_tex_2d), (1, gpu_m)])
            expected_ext_a1 = reference_external(tex_2d, full_crop, 512, 64, mfield, (1.0, 1.0), (1.0, 1.0))
            results.append(compare(f"{args.label}-external-{mtag}",
                                   actual_ext_a1, expected_ext_a1, 0.005, True, out_dir))

        vpad_tex, vpad_crop = external_vertical_pad_texture()
        gpu_vpad = runner.texture(vpad_tex.shape[1], vpad_tex.shape[0], vpad_tex)
        runner.set4f(external_program, "uCrop", vpad_crop)
        runner.set2f(external_program, "uHalfTexel", 0.5 / vpad_tex.shape[1], 0.5 / vpad_tex.shape[0])
        actual_vpad = runner.render(external_program, 512, 32, [(0, gpu_vpad), (1, gpu_aniso_motion)])
        expected_vpad = reference_external(vpad_tex, vpad_crop, 512, 32, aniso_motion, (1.0, 1.0), (1.0, 1.0))
        results.append(compare(f"{args.label}-external-vertical-pad",
                               actual_vpad, expected_vpad, 0.005, True, out_dir))

        # kBlitExtGsrFs: single-pass OES 12-tap Lanczos2 + eye-seam isolation + foveated-only sharpening
        runner.set4f(blit_ext_gsr_program, "uRect", (0.0, 0.0, 1.0, 1.0))
        runner.set1i(blit_ext_gsr_program, "uFoveated", 0)
        runner.set1i(blit_ext_gsr_program, "uFoveaDebug", 0)
        runner.set1i(blit_ext_gsr_program, "uTex", 0)
        runner.set1f(blit_ext_gsr_program, "uSharpen", 0.5)
        runner.set1f(blit_ext_gsr_program, "uVibrance", 0.0)
        runner.set1f(blit_ext_gsr_program, "uDarkGamma", 0.0)
        for width, gradient in ((16, False), (16, True), (52, False)):
            texture = gsr_texture(gradient, width)
            crop_full = (0.0, 0.0, 1.0, 1.0)
            gpu_texture = runner.texture(texture.shape[1], texture.shape[0], texture)
            runner.set4f(blit_ext_gsr_program, "uCrop", crop_full)
            runner.set2f(blit_ext_gsr_program, "uInvTexSize", 1.0 / texture.shape[1], 1.0 / texture.shape[0])
            actual = runner.render(blit_ext_gsr_program, texture.shape[1], texture.shape[0], [(0, gpu_texture)])
            expected = reference_blit_ext_gsr(texture, crop_full, texture.shape[1], texture.shape[0])
            results.append(compare(f"{args.label}-blitextgsr-w{width}-{'gradient' if gradient else 'solid'}",
                                   actual, expected, 0.01, not gradient, out_dir))
        texture, crop = external_single_sided_texture()
        gpu_texture = runner.texture(texture.shape[1], texture.shape[0], texture)
        runner.set4f(blit_ext_gsr_program, "uCrop", crop)
        runner.set2f(blit_ext_gsr_program, "uInvTexSize", 1.0 / texture.shape[1], 1.0 / texture.shape[0])
        actual = runner.render(blit_ext_gsr_program, 512, 8, [(0, gpu_texture)])
        expected = reference_blit_ext_gsr(texture, crop, 512, 8)
        results.append(compare(f"{args.label}-blitextgsr-one-sided-pad", actual, expected, 0.01, True, out_dir))

        fov_tex = gsr_texture(True, 32)
        gpu_fov = runner.texture(fov_tex.shape[1], fov_tex.shape[0], fov_tex)
        fov_starts = (0.15, 0.2, 0.35, 0.1)
        fov_layout = (0.45, 0.5, 0.5)
        runner.set1i(blit_ext_gsr_program, "uFoveated", 1)
        runner.set4f(blit_ext_gsr_program, "uFoveaStart", fov_starts)
        runner.set2f(blit_ext_gsr_program, "uInvTexSize", 1.0 / fov_tex.shape[1], 1.0 / fov_tex.shape[0])
        loc_layout = runner.uniform_location(blit_ext_gsr_program, "uFoveaLayout")
        if loc_layout >= 0:
            runner.gl("glUniform3f", None, ctypes.c_int, ctypes.c_float, ctypes.c_float, ctypes.c_float)(
                loc_layout, *fov_layout)
        runner.set4f(blit_ext_gsr_program, "uCrop", (0.0, 0.0, 1.0, 1.0))
        actual = runner.render(blit_ext_gsr_program, 64, 16, [(0, gpu_fov)])
        expected = reference_blit_ext_gsr(fov_tex, (0.0, 0.0, 1.0, 1.0), 64, 16, True, fov_starts, fov_layout)
        results.append(compare(f"{args.label}-blitextgsr-foveated", actual, expected, 0.015, False, out_dir))

        # kGsrFs with uFoveated=1: verify periphery skips sharpening and fovea stays aligned with 1 - vUv.y
        runner.set4f(gsr_program, "uViewport", (1.0 / fov_tex.shape[1], 1.0 / fov_tex.shape[0],
                                                float(fov_tex.shape[1]), float(fov_tex.shape[0])))
        runner.set1i(gsr_program, "uFoveated", 1)
        runner.set4f(gsr_program, "uFoveaStart", fov_starts)
        runner.set1f(gsr_program, "uFoveaSize", fov_layout[0])
        actual_gsr_fov = runner.render(gsr_program, fov_tex.shape[1], fov_tex.shape[0], [(0, gpu_fov)])
        # Build masked reference by blending plain bilinear (periphery) with full 12-tap SGSR (fovea)
        expected_base = np.empty_like(actual_gsr_fov)
        expected_gsr_full = reference_gsr(fov_tex)
        for yy in range(fov_tex.shape[0]):
            for xx in range(fov_tex.shape[1]):
                vu = ((xx + 0.5) / fov_tex.shape[1], (yy + 0.5) / fov_tex.shape[0])
                eye_f = 1 if vu[0] >= 0.5 else 0
                ax, ay = fov_starts[0:2] if eye_f == 0 else fov_starts[2:4]
                px_f, py_f = vu[0] * 2.0 - eye_f, 1.0 - vu[1]
                d_in = min(px_f - ax, (ax + fov_layout[0]) - px_f, py_f - ay, (ay + fov_layout[0]) - py_f)
                tt = clamp(d_in / 0.015, 0.0, 1.0)
                fw = tt * tt * (3.0 - 2.0 * tt)
                base_px = sample_bilinear(fov_tex, *vu)
                expected_base[yy, xx, :3] = base_px[:3] * (1.0 - fw) + expected_gsr_full[yy, xx, :3] * fw
                expected_base[yy, xx, 3] = 1.0
        results.append(compare(f"{args.label}-gsr-foveated", actual_gsr_fov, expected_base, 0.015, False, out_dir))

        # kBlitExtFs (ApplyCasExt): verify 1.5*halfTexel inner seam isolation under 2828/2880 one-sided padding
        texture, crop = external_single_sided_texture()
        gpu_texture = runner.texture(texture.shape[1], texture.shape[0], texture)
        runner.set4f(blit_ext_program, "uRect", (0.0, 0.0, 1.0, 1.0))
        runner.set4f(blit_ext_program, "uCrop", crop)
        runner.set1i(blit_ext_program, "uFoveated", 0)
        runner.set1i(blit_ext_program, "uFoveaDebug", 0)
        runner.set1i(blit_ext_program, "uTex", 0)
        runner.set2f(blit_ext_program, "uInvTexSize", 1.0 / texture.shape[1], 1.0 / texture.shape[0])
        runner.set1f(blit_ext_program, "uSharpen", 0.5)
        runner.set1f(blit_ext_program, "uVibrance", 0.0)
        runner.set1f(blit_ext_program, "uDarkGamma", 0.0)
        actual_blit = runner.render(blit_ext_program, 512, 8, [(0, gpu_texture)])
        expected_blit = reference_external(texture, crop, 512, 8, np.zeros((2, 2, 4), dtype=np.float32))
        results.append(compare(f"{args.label}-blitext-one-sided-pad", actual_blit, expected_blit, 0.005, True, out_dir))

        # Task 4.2: OpenGL 1:1 fovea round-trip proof with even-pixel snapped origin on non-binary density
        eye_w, eye_h = 224, 64
        enc_eye_w, enc_eye_h = 144, 44
        F_val = 0.50
        sx_val = (enc_eye_w / eye_w - F_val) / (1.0 - F_val)  # 2/7
        sy_val = (enc_eye_h / eye_h - F_val) / (1.0 - F_val)  # 3/8
        shift_x = round((0.2263158 * (1.0 - sx_val) * eye_w) / 2.0) * 2
        shift_y = round((0.1634146 * (1.0 - sy_val) * eye_h) / 2.0) * 2
        ax_snap = shift_x / ((1.0 - sx_val) * eye_w)
        ay_snap = shift_y / ((1.0 - sy_val) * eye_h)
        squeezed = np.zeros((enc_eye_h, enc_eye_w * 2, 4), dtype=np.float32)
        squeezed[:, :, 3] = 1.0
        for ky in range(enc_eye_h):
            for kx in range(enc_eye_w):
                val = 1.0 if (((kx + shift_x) ^ (ky + shift_y)) & 1) else 0.0
                squeezed[ky, kx, :3] = (val, val, val)
                squeezed[ky, enc_eye_w + kx, :3] = (val, val, val)
        gpu_sq = runner.texture(squeezed.shape[1], squeezed.shape[0], squeezed)
        runner.set4f(blit_ext_program, "uCrop", (0.0, 0.0, 1.0, 1.0))
        runner.set1i(blit_ext_program, "uFoveated", 1)
        runner.set4f(blit_ext_program, "uFoveaStart", (ax_snap, ay_snap, ax_snap, ay_snap))
        loc_l = runner.uniform_location(blit_ext_program, "uFoveaLayout")
        if loc_l >= 0:
            runner.gl("glUniform3f", None, ctypes.c_int, ctypes.c_float, ctypes.c_float, ctypes.c_float)(
                loc_l, F_val, sx_val, sy_val)
        runner.set2f(blit_ext_program, "uInvTexSize", 1.0 / squeezed.shape[1], 1.0 / squeezed.shape[0])
        runner.set1f(blit_ext_program, "uSharpen", 0.0)
        actual_rt = runner.render(blit_ext_program, eye_w * 2, eye_h, [(0, gpu_sq)])
        # Build exact expected 1px pattern inside the center box of left eye and extract just that ROI
        x0 = math.ceil(ax_snap * eye_w) + 3
        x1 = math.floor((ax_snap + F_val) * eye_w) - 3
        my0 = math.ceil(ay_snap * eye_h) + 3
        my1 = math.floor((ay_snap + F_val) * eye_h) - 3
        # Render output is GL bottom-up (row ry corresponds to top-down my = eye_h - 1 - ry)
        y0 = eye_h - 1 - my1
        y1 = eye_h - my0
        roi_actual = actual_rt[y0:y1, x0:x1]
        roi_expected = np.ones_like(roi_actual)
        for ry in range(y0, y1):
            my = eye_h - 1 - ry
            for rx in range(x0, x1):
                w = 1.0 if ((rx ^ my) & 1) else 0.0
                roi_expected[ry - y0, rx - x0, :3] = (w, w, w)
        results.append(compare(f"{args.label}-blitext-fovea-1px-roundtrip", roi_actual, roi_expected, 0.004, False, out_dir))
        report = {
            "verified_at_utc": datetime.now(timezone.utc).isoformat(),
            "status": "VERIFIED(host GL)" if all(item["passed"] for item in results) else "FAILED",
            "source": str(SOURCE),
            "source_sha256": hashlib.sha256(SOURCE.read_bytes()).hexdigest(),
            "mutations": args.mutate,
            "context": {"version": context.version, "renderer": context.renderer, "glsl": context.glsl},
            "coordinate_contract": {
                "gsr": "main passes normalized UV; GatherEye converts to footprint uv.x*width-0.5 and keeps both gather columns inside the raster eye",
                "external": "crop is actual-buffer UV; seam is crop.x + 0.5*crop.z; only the inner seam receives one half-texel inset",
            },
            "hand_calculations": [
                "GSR right-eye first pixel: uv.x=0.5, footprint=7.5<lo=8, replicate right-eye texel 8 blue; old helper gathers texel 7 red",
                "GSR left-eye last pixel: uv.x=7/16, footprint=6.5, base=6, taps 6/7 remain red",
                "GSR left boundary: textureGather .w=(i0,j0) is the left column; the old vec4(g.x,g.x,g.z,g.z) used g.z=(i1,j0) from the next column",
                "GSR rounding: (base+0.5)/W puts u*W-0.5 on a floor() edge; (base+1.0)/W gives 0.5 texel of float32 margin. 578 even widths in 4..8192 shift a column; W=2496/2828/2880/5376 give 123/174/162/268 bad columns",
                "External left seam: seam=1430 px, clamp to 1429.5/2880 (texel 1429 center), no blue blend",
                "External right seam: clamp to 1430.5/2880 (texel 1430 center), no 10.5 px crop shift",
                "External one-sided pad: right-only padding 2828/2880 makes true seam texel 1414.0 but crop midpoint 1413.75; 1.0 half-texel gives 25% left-eye bleed, 1.5 half-texels lands exactly on 1414.0",
            ],
            "fixtures": {
                "gsr": "16x8 / 52x8 / 2880x8, left red/right blue or asymmetric gradients; 52 and 2880 are non-power-of-two widths that expose the floor() discontinuity",
                "external": "2880x16 actual buffer, 2828x14 crop at offset (16,1), 36 px right and 1 px vertical padding; plus right-only padding 2828/2880 (crop 0..2827.5), which exposes one-sided seam offset",
            },
            "results": results,
            "real_device_verified": False,
        }
        report_path = out_dir / f"{args.label}.json"
        report_path.write_text(json.dumps(report, ensure_ascii=False, indent=2), encoding="utf-8")
        for item in results:
            if "mismatch_pixels" in item:
                print(f"{'PASS' if item['passed'] else 'FAIL'} {item['name']} "
                      f"mismatch={item['mismatch_pixels']} max_error={item['max_abs_error']:.6f} "
                      f"isolation={item['isolation_errors']} finite={item['finite']}")
            else:
                print(f"{'PASS' if item['passed'] else 'FAIL'} {item['name']} "
                      f"centered_bad={sum(item['centered_bad_columns'].values())} "
                      f"legacy_bad_widths={item['legacy_bad_even_widths_4_8192']}")
        print(f"REPORT {report_path}")
        print(f"CONTEXT {context.version} | {context.renderer} | {context.glsl}")
        if not all(item["passed"] for item in results):
            return 1
        if args.selftest:
            return selftest_mutations(out_dir, args.label)
        return 0
    finally:
        context.close()


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as error:
        traceback.print_exc()
        print(f"ERROR {type(error).__name__}: {error}", file=sys.stderr)
        # R11 E11-03: 2 is the gate's SKIP code; a crash must read as FAIL.
        sys.exit(1)
