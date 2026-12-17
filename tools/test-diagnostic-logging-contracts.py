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


def check_headset_diagnostics(xr_loader: str, xr_ctx: str, xr_input: str, dec: str, client: str, hmd_app: str) -> bool:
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
        and "std::max<uint32_t>(1u, uint32_t(double(m_rxDiagFramesLost) / secs + 0.5))" in client
        and "m_rxDiagQueueSamples ? (m_rxDiagQueueMs / m_rxDiagQueueSamples) : 0.0" in client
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
        and "if (len == 0 || len >= MAX_PATH) return {};" in util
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

    if not check_headset_diagnostics(xr_loader, xr_ctx, xr_input, dec, client, hmd_app):
        print("FAIL: headset diagnostic logging contract failed")
        return 1
    if not check_pc_diagnostics_and_guards(
        gpu, pc_app, util, session, vr_stream, desktop_stream,
        nvenc, amf, mf, capture, audio, bridge, steamvr,
    ):
        print("FAIL: PC diagnostic logging / edge-case contract failed")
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
        client.replace("std::max<uint32_t>(1u, uint32_t(double(m_rxDiagFramesLost) / secs + 0.5))",
                       "uint32_t(double(m_rxDiagFramesLost) / secs)", 1),
        hmd_app,
    )
    assert not check_headset_diagnostics(
        xr_loader, xr_ctx, xr_input, dec,
        client.replace("m_rxDiagQueueSamples ? (m_rxDiagQueueMs / m_rxDiagQueueSamples) : 0.0",
                       "m_rxDiagQueueMs / n", 1),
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

    print("PASS: RinCast v2.2 diagnostic logging & edge-case contracts enforced (8 negative mutations rejected)")
    return 0


if __name__ == "__main__":
    sys.exit(main())

